/*
 * MarvellAirPort - bulk data path tests against a simulated firmware side.
 *
 * The simulated firmware owns its half of the two rings exactly as the 8897
 * does: it reads the TX write pointer out of MV_REG_WR_DATA_PTR_Q0_Q1, walks
 * the descriptors the host filled in, and publishes its read pointer through
 * the upper field of MV_REG_RD_DATA_PTR_Q0_Q1; on the RX side it writes a
 * frame into the next buffer, advances the lower field of 0xC08C and never
 * touches the host-owned descriptor.  Both directions share the registers, so
 * the fake composes each write the same way the hardware does: TX pointer in
 * bits 16..26, RX pointer in bits 0..10.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>

#include "marvell/mv_data.h"
#include "mv_test.h"

/* The data registers (0xC05C, 0xC08C) live above test_evt's 4 KiB window, so
 * the fake card maps the whole 64 KiB register BAR. */
#define FAKE_REG_WORDS       0x10000u
#define FAKE_TX_DESC_PADDR   0x00100000u
#define FAKE_RX_DESC_PADDR   0x00110000u
#define FAKE_TX_BUFS_PADDR   0x00300000ull
#define FAKE_RX_BUFS_PADDR   0x00400000ull

static uint32_t g_regs[FAKE_REG_WORDS / 4];
static uint8_t g_tx_desc[MV_TX_RING_SIZE * MV_PFU_DESC_SIZE];
static uint8_t g_rx_desc[MV_RX_RING_SIZE * MV_PFU_DESC_SIZE];
static uint8_t g_tx_bufs[MV_TX_RING_SIZE * MV_TX_BUF_SIZE];
static uint8_t g_rx_bufs[MV_RX_RING_SIZE * MV_RX_BUF_SIZE];

/* Firmware's own pointers. */
static uint32_t g_tx_rd;
static uint32_t g_rx_wr;

/* ASPM workaround observation. */
static uint32_t g_pci_reads;
static uint32_t g_last_pci_where;

static mv_status_t fake_read(void *ctx, uint32_t reg, uint32_t *val)
{
    (void)ctx;
    if (reg + 4 > FAKE_REG_WORDS)
        return MV_EIO;
    *val = g_regs[reg / 4];
    return MV_OK;
}

static mv_status_t fake_write(void *ctx, uint32_t reg, uint32_t val)
{
    (void)ctx;
    if (reg + 4 > FAKE_REG_WORDS)
        return MV_EIO;
    g_regs[reg / 4] = val;
    return MV_OK;
}

static mv_status_t fake_dma_alloc(void *ctx, size_t size, void **vaddr,
                                  uint64_t *paddr)
{
    (void)ctx;
    (void)size;
    *vaddr = NULL;
    *paddr = 0;
    return MV_ENOTSUP;
}

static void fake_dma_free(void *ctx, size_t size, void *vaddr, uint64_t paddr)
{
    (void)ctx;
    (void)size;
    (void)vaddr;
    (void)paddr;
}

static void fake_delay_us(void *ctx, uint32_t us)
{
    (void)ctx;
    (void)us;
}

static void fake_delay_ms(void *ctx, uint32_t ms)
{
    (void)ctx;
    (void)ms;
}

static mv_status_t fake_pci_read(void *ctx, uint8_t where, uint32_t *val)
{
    (void)ctx;
    g_pci_reads++;
    g_last_pci_where = where;
    *val = 0x11ab2b38u;
    return MV_OK;
}

static const mv_hw_ops_t g_fake_ops = {
    fake_read, fake_write, fake_dma_alloc, fake_dma_free, fake_delay_us,
    fake_delay_ms, fake_pci_read,
};

/* Firmware publishes its two pointers into the shared read-pointer register,
 * preserving the RX write pointer's rollover bit like the card does. */
static void fake_publish_fw_ptrs(void)
{
    g_regs[MV_REG_RD_DATA_PTR_Q0_Q1 / 4] =
        g_tx_rd | (g_rx_wr & MV_RX_WRAP_MASK);
}

/* Firmware consumes `n` more TX descriptors. */
static void fake_tx_complete(uint32_t n)
{
    while (n-- != 0)
        g_tx_rd = mv_tx_ptr_advance(g_tx_rd);
    fake_publish_fw_ptrs();
}

/* Firmware side of one TX slot: follow the descriptor's paddr to the bytes. */
static const uint8_t *fake_tx_frame(uint32_t index, size_t *len)
{
    const uint8_t *desc = g_tx_desc + (size_t)index * MV_PFU_DESC_SIZE;
    uint64_t paddr = mv_pfu_desc_paddr(desc);
    uint64_t off;

    if (paddr < FAKE_TX_BUFS_PADDR)
        return NULL;
    off = paddr - FAKE_TX_BUFS_PADDR;
    if (off + mv_pfu_desc_len(desc) > sizeof(g_tx_bufs))
        return NULL;
    *len = mv_pfu_desc_len(desc);
    return g_tx_bufs + (size_t)off;
}

/* Firmware side of one RX frame: header plus payload, then the write pointer.
 * The descriptor is not touched: it belongs to the host, exactly as
 * mwifiex_pcie_process_recv_data assumes (pcie.c:1613-1619). */
static void fake_rx_push_raw(uint16_t type, const uint8_t *payload,
                             size_t payload_len, uint16_t total_override)
{
    uint32_t index = g_rx_wr & MV_RX_PTR_MASK;
    uint8_t *buf = g_rx_bufs + (size_t)index * MV_RX_BUF_SIZE;
    uint16_t total = (uint16_t)(payload_len + MV_INTF_HDR_LEN);

    if (total_override != 0)
        total = total_override;

    mv_intf_hdr_write(buf, total, type);
    if (payload != NULL && payload_len != 0)
        memcpy(buf + MV_INTF_HDR_LEN, payload, payload_len);

    g_rx_wr = mv_rx_ptr_advance(g_rx_wr);
    fake_publish_fw_ptrs();
}

static void fake_rx_push(const uint8_t *payload, size_t payload_len)
{
    fake_rx_push_raw(MV_TYPE_DATA, payload, payload_len, 0);
}

static void fake_reset(void)
{
    memset(g_regs, 0, sizeof(g_regs));
    memset(g_tx_desc, 0, sizeof(g_tx_desc));
    memset(g_rx_desc, 0, sizeof(g_rx_desc));
    memset(g_tx_bufs, 0, sizeof(g_tx_bufs));
    memset(g_rx_bufs, 0, sizeof(g_rx_bufs));
    g_tx_rd = 0;
    g_rx_wr = 0;
    g_pci_reads = 0;
    g_last_pci_where = 0xffffffffu;
}

static mv_hw_t g_hw;
static mv_tx_ring_t g_tx;
static mv_rx_ring_t g_rx;

static void setup(void)
{
    fake_reset();
    g_hw.ops = &g_fake_ops;
    g_hw.ctx = NULL;

    CHECK_EQ(mv_tx_ring_init(&g_tx, &g_hw, g_tx_desc, FAKE_TX_DESC_PADDR,
                             g_tx_bufs, FAKE_TX_BUFS_PADDR),
             MV_OK);
    CHECK_EQ(mv_rx_ring_init(&g_rx, &g_hw, g_rx_desc, FAKE_RX_DESC_PADDR,
                             g_rx_bufs, FAKE_RX_BUFS_PADDR),
             MV_OK);
}

static void expect_tx_desc(uint8_t *out, uint16_t total, uint64_t paddr)
{
    mv_pfu_desc_set(out, (uint16_t)(MV_BD_FIRST_DESC | MV_BD_LAST_DESC), 0,
                    total, total, paddr);
}

static void fill_frame(uint8_t *frame, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++)
        frame[i] = (uint8_t)(i * 7u + 1u);
}

TEST_CASE(data_ring_init)
{
    uint8_t zero[MV_PFU_DESC_SIZE];
    unsigned i;

    memset(zero, 0, sizeof(zero));
    setup();

    /* TX starts empty: every descriptor zero, write pointer 0 (pcie.c:987),
     * firmware read pointer 0 (pcie.c:989-990). */
    for (i = 0; i < MV_TX_RING_SIZE; i++)
        CHECK_MEM(g_tx_desc + (size_t)i * MV_PFU_DESC_SIZE, zero,
                  MV_PFU_DESC_SIZE);
    CHECK_EQ(g_tx.wrptr, 0u);
    CHECK_EQ(g_tx.rdptr, 0u);
    CHECK_EQ(g_tx.pending, 0u);
    CHECK_EQ(mv_tx_ring_full(&g_tx), 0);
    CHECK_EQ(g_tx.sent, 0u);
    CHECK_EQ(g_tx.dropped, 0u);
    CHECK_EQ(g_tx.errors, 0u);

    /* RX read pointer starts at index 0 with the rollover bit set
     * (pcie.c:1061), OR'd with the TX half of the shared register. */
    CHECK_EQ(g_rx.rdptr, (uint32_t)MV_BD_RX_ROLLOVER);
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)MV_BD_RX_ROLLOVER);
    CHECK_EQ(g_rx.in_flight, 0);

    for (i = 0; i < MV_RX_RING_SIZE; i++) {
        const uint8_t *d = g_rx_desc + (size_t)i * MV_PFU_DESC_SIZE;

        CHECK_EQ(mv_pfu_desc_flags(d),
                 (uint16_t)(MV_BD_SOP | MV_BD_EOP));
        CHECK_EQ(mv_pfu_desc_len(d), (uint16_t)MV_RX_BUF_SIZE);
        CHECK_EQ(mv_get_le16(d + MV_PFU_OFF_FRAGLEN),
                 (uint16_t)MV_RX_BUF_SIZE);
        CHECK_EQ(mv_get_le16(d + MV_PFU_OFF_OFFSET), 0u);
        CHECK_EQ(mv_pfu_desc_paddr(d),
                 FAKE_RX_BUFS_PADDR + (uint64_t)i * MV_RX_BUF_SIZE);
        CHECK_EQ(mv_get_le32(d + MV_PFU_OFF_RESERVED), 0u);
    }
}

TEST_CASE(data_tx_single_frame)
{
    uint8_t frame[60];
    uint8_t expected[MV_PFU_DESC_SIZE];
    const uint8_t *seen;
    size_t seen_len = 0;
    uint16_t total = (uint16_t)(sizeof(frame) + MV_INTF_HDR_LEN);

    setup();
    fill_frame(frame, sizeof(frame));

    CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_OK);
    CHECK_EQ(g_tx.sent, 1u);
    CHECK_EQ(g_tx.pending, 1u);
    CHECK_EQ(g_tx.dropped, 0u);

    /* The ASPM workaround read happened exactly once, at config offset 0. */
    CHECK_EQ(g_pci_reads, 1u);
    CHECK_EQ(g_last_pci_where, (uint32_t)MV_PCI_CFG_VENDOR_ID);

    /* Descriptor is byte-exact: FIRST|LAST, offset 0, len = frag_len = total
     * including the interface header (pcie.c:1451-1458). */
    expect_tx_desc(expected, total, FAKE_TX_BUFS_PADDR);
    CHECK_MEM(g_tx_desc, expected, MV_PFU_DESC_SIZE);
    CHECK_EQ(mv_pfu_desc_flags(g_tx_desc),
             (uint16_t)(MV_BD_FIRST_DESC | MV_BD_LAST_DESC));
    CHECK_EQ(mv_pfu_desc_len(g_tx_desc), total);
    CHECK_EQ(mv_pfu_desc_paddr(g_tx_desc), FAKE_TX_BUFS_PADDR);

    /* Interface header counts itself and says data. */
    CHECK_EQ(mv_intf_hdr_len(g_tx_bufs), total);
    CHECK_EQ(mv_intf_hdr_type(g_tx_bufs), (uint16_t)MV_TYPE_DATA);
    CHECK_MEM(g_tx_bufs + MV_INTF_HDR_LEN, frame, sizeof(frame));

    /* Write pointer published as TX index 1 in the upper field, with the RX
     * read pointer (0x400) preserved in the lower field. */
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)(MV_BD_TX_START_PTR | MV_BD_RX_ROLLOVER));
    CHECK_EQ(g_regs[MV_REG_CPU_INT_EVENT / 4], MV_CPU_INTR_DNLD_RDY);

    /* What firmware actually reads through the descriptor. */
    seen = fake_tx_frame(0, &seen_len);
    CHECK(seen != NULL);
    CHECK_EQ(seen_len, total);
    if (seen != NULL) {
        CHECK_EQ(mv_intf_hdr_len(seen), total);
        CHECK_MEM(seen + MV_INTF_HDR_LEN, frame, sizeof(frame));
    }
}

TEST_CASE(data_tx_full_ring)
{
    uint8_t frame[14];
    uint8_t full_snapshot[MV_PFU_DESC_SIZE];
    unsigned i;

    setup();
    fill_frame(frame, sizeof(frame));

    for (i = 0; i < MV_TX_RING_SIZE; i++)
        CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_OK);

    CHECK_EQ(g_tx.sent, (uint32_t)MV_TX_RING_SIZE);
    CHECK_EQ(mv_tx_ring_full(&g_tx), 1);
    /* 32 advances: index 0 again with the rollover bit set. */
    CHECK_EQ(g_tx.wrptr, (uint32_t)MV_BD_TX_ROLLOVER);
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)(MV_BD_TX_ROLLOVER | MV_BD_RX_ROLLOVER));

    memcpy(full_snapshot, g_tx_desc, sizeof(full_snapshot));
    g_regs[MV_REG_CPU_INT_EVENT / 4] = 0;
    CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_EAGAIN);
    CHECK_EQ(g_tx.sent, (uint32_t)MV_TX_RING_SIZE);
    CHECK_EQ(g_tx.dropped, 1u);
    CHECK_EQ(g_tx.wrptr, (uint32_t)MV_BD_TX_ROLLOVER);
    /* The full path still kicks the doorbell so firmware drains (pcie.c:1509). */
    CHECK_EQ(g_regs[MV_REG_CPU_INT_EVENT / 4], MV_CPU_INTR_DNLD_RDY);
    /* A rejected frame must not disturb anything firmware may be reading. */
    CHECK_MEM(g_tx_desc, full_snapshot, sizeof(full_snapshot));

    /* One completion frees exactly one slot. */
    fake_tx_complete(1);
    CHECK_EQ(mv_tx_ring_complete(&g_tx, NULL), MV_OK);
    CHECK_EQ(mv_tx_ring_full(&g_tx), 0);
    CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_OK);
    CHECK_EQ(g_tx.sent, (uint32_t)MV_TX_RING_SIZE + 1u);
}

TEST_CASE(data_tx_without_pci_read_op)
{
    mv_hw_ops_t no_pci = g_fake_ops;
    mv_hw_t hw;
    uint8_t frame[20];

    setup();
    /* A host that has not implemented the optional config-space read must not
     * fault on a NULL operation slot, and the frame must still reach firmware:
     * the ASPM workaround is best effort. */
    no_pci.pci_read32 = NULL;
    hw.ops = &no_pci;
    hw.ctx = NULL;

    CHECK_EQ(mv_tx_ring_init(&g_tx, &hw, g_tx_desc, FAKE_TX_DESC_PADDR,
                             g_tx_bufs, FAKE_TX_BUFS_PADDR),
             MV_OK);
    fill_frame(frame, sizeof(frame));

    CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_OK);
    CHECK_EQ(g_tx.sent, 1u);
    CHECK_EQ(g_tx.errors, 1u); /* the skipped read is counted */
    CHECK_EQ(g_pci_reads, 0u);
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)(MV_BD_TX_START_PTR | MV_BD_RX_ROLLOVER));
    CHECK_EQ(g_regs[MV_REG_CPU_INT_EVENT / 4], MV_CPU_INTR_DNLD_RDY);
}

TEST_CASE(data_tx_oversize)
{
    static uint8_t frame[MV_TX_BUF_SIZE];

    setup();

    CHECK_EQ(mv_tx_send_frame(&g_tx, frame, 0), MV_EINVAL);
    CHECK_EQ(mv_tx_send_frame(&g_tx, frame,
                              (size_t)(MV_TX_BUF_SIZE - MV_INTF_HDR_LEN)),
             MV_OK);
    /* The 4-byte interface header must fit with the frame. */
    CHECK_EQ(mv_tx_send_frame(&g_tx, frame,
                              (size_t)(MV_TX_BUF_SIZE - MV_INTF_HDR_LEN + 1)),
             MV_EINVAL);
    CHECK_EQ(g_tx.sent, 1u);
    CHECK_EQ(g_tx.dropped, 2u);
}

TEST_CASE(data_tx_complete_zero)
{
    uint32_t n = 99;

    setup();

    CHECK_EQ(mv_tx_ring_complete(&g_tx, &n), MV_OK);
    CHECK_EQ(n, 0u);
    CHECK_EQ(g_tx.completed, 0u);
    CHECK_EQ(g_tx.rdptr, 0u);
}

TEST_CASE(data_tx_complete_one)
{
    uint8_t frame[32];
    uint8_t zero[MV_PFU_DESC_SIZE];
    uint32_t n = 0;

    memset(zero, 0, sizeof(zero));
    setup();
    fill_frame(frame, sizeof(frame));
    CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_OK);
    CHECK_EQ(g_tx_desc[MV_PFU_OFF_LEN], (uint8_t)((sizeof(frame) + 4u) & 0xffu));

    fake_tx_complete(1);
    CHECK_EQ(mv_tx_ring_complete(&g_tx, &n), MV_OK);
    CHECK_EQ(n, 1u);
    CHECK_EQ(g_tx.completed, 1u);
    CHECK_EQ(g_tx.pending, 0u);
    CHECK_EQ(g_tx.rdptr, (uint32_t)MV_BD_TX_START_PTR);
    /* The reclaimed descriptor is zeroed so firmware cannot fetch it again. */
    CHECK_MEM(g_tx_desc, zero, MV_PFU_DESC_SIZE);

    CHECK_EQ(mv_tx_ring_complete(&g_tx, &n), MV_OK);
    CHECK_EQ(n, 0u);
}

TEST_CASE(data_tx_complete_wrap)
{
    uint8_t frame[20];
    uint8_t zero[MV_PFU_DESC_SIZE];
    uint32_t n = 0;
    unsigned i;

    memset(zero, 0, sizeof(zero));
    setup();
    fill_frame(frame, sizeof(frame));

    /* Fill the ring completely, then let firmware reclaim 30 of 32. */
    for (i = 0; i < MV_TX_RING_SIZE; i++)
        CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_OK);
    fake_tx_complete(30);
    CHECK_EQ(mv_tx_ring_complete(&g_tx, &n), MV_OK);
    CHECK_EQ(n, 30u);
    CHECK_EQ(g_tx.rdptr, 30u << MV_TX_PTR_SHIFT);

    /* Two more frames fill indices 0 and 1 again, past the wrap. */
    CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_OK);
    CHECK_EQ(mv_tx_send_frame(&g_tx, frame, sizeof(frame)), MV_OK);
    CHECK_EQ(g_tx.wrptr, (uint32_t)(MV_BD_TX_ROLLOVER | (2u << MV_TX_PTR_SHIFT)));
    /* The slots above the wrap were rewritten with real descriptors. */
    CHECK_EQ(mv_pfu_desc_len(g_tx_desc + 30 * MV_PFU_DESC_SIZE),
             (uint16_t)(sizeof(frame) + MV_INTF_HDR_LEN));
    CHECK_EQ(mv_pfu_desc_len(g_tx_desc + 31 * MV_PFU_DESC_SIZE),
             (uint16_t)(sizeof(frame) + MV_INTF_HDR_LEN));

    /* Firmware now consumes four descriptors across the wrap: indices 30,
     * 31, 0, 1.  Both sides must land on index 2 with rollover set. */
    fake_tx_complete(4);
    CHECK_EQ(mv_tx_ring_complete(&g_tx, &n), MV_OK);
    CHECK_EQ(n, 4u);
    CHECK_EQ(g_tx.completed, 34u);
    CHECK_EQ(g_tx.rdptr, g_tx.wrptr);
    CHECK_EQ(g_tx.rdptr, (uint32_t)(MV_BD_TX_ROLLOVER | (2u << MV_TX_PTR_SHIFT)));
    CHECK_EQ(g_tx.pending, 0u);
    CHECK_EQ(mv_tx_ring_full(&g_tx), 0);

    /* The four reclaimed slots are all zeroed, including the two below the
     * wrap and the two above it.  Index 2 was zeroed too: the first 30
     * descriptors consumed by the first completion covered it. */
    CHECK_MEM(g_tx_desc + 30 * MV_PFU_DESC_SIZE, zero, MV_PFU_DESC_SIZE);
    CHECK_MEM(g_tx_desc + 31 * MV_PFU_DESC_SIZE, zero, MV_PFU_DESC_SIZE);
    CHECK_MEM(g_tx_desc + 0 * MV_PFU_DESC_SIZE, zero, MV_PFU_DESC_SIZE);
    CHECK_MEM(g_tx_desc + 1 * MV_PFU_DESC_SIZE, zero, MV_PFU_DESC_SIZE);
    CHECK_MEM(g_tx_desc + 2 * MV_PFU_DESC_SIZE, zero, MV_PFU_DESC_SIZE);
}

TEST_CASE(data_rx_single_frame)
{
    uint8_t payload[40];
    const uint8_t *frame = NULL;
    size_t len = 0;
    const uint8_t *slot = g_rx_bufs;

    setup();
    fill_frame(payload, sizeof(payload));
    fake_rx_push(payload, sizeof(payload));

    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 1);
    CHECK_EQ(g_rx.received, 1u);
    CHECK_EQ(len, sizeof(payload));
    /* The interface header is consumed: the returned pointer is exactly four
     * bytes into the slot. */
    CHECK(frame == slot + MV_INTF_HDR_LEN);
    CHECK_MEM(frame, payload, sizeof(payload));

    /* Nothing is recycled while the frame is in flight. */
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)MV_BD_RX_ROLLOVER);
    CHECK_EQ(mv_pfu_desc_len(g_rx_desc), (uint16_t)MV_RX_BUF_SIZE);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), MV_EAGAIN);
    CHECK_EQ(g_rx.received, 1u);

    CHECK_EQ(mv_rx_ring_release(&g_rx), MV_OK);
    CHECK_EQ(g_rx.in_flight, 0);
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)(MV_BD_RX_ROLLOVER | 1u));
    CHECK_EQ(mv_pfu_desc_flags(g_rx_desc),
             (uint16_t)(MV_BD_SOP | MV_BD_EOP));
    CHECK_EQ(mv_pfu_desc_len(g_rx_desc), (uint16_t)MV_RX_BUF_SIZE);
    CHECK_EQ(mv_pfu_desc_paddr(g_rx_desc), FAKE_RX_BUFS_PADDR);

    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
}

TEST_CASE(data_rx_empty)
{
    const uint8_t *frame = NULL;
    size_t len = 0;

    setup();

    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
    CHECK_EQ(g_rx.received, 0u);
    CHECK_EQ(g_rx.errors, 0u);
    /* An empty ring does not move the read pointer. */
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)MV_BD_RX_ROLLOVER);
}

TEST_CASE(data_rx_wrap)
{
    uint8_t payload[16];
    const uint8_t *frame = NULL;
    size_t len = 0;
    unsigned i;

    setup();
    fill_frame(payload, sizeof(payload));

    for (i = 0; i < MV_RX_RING_SIZE + 1; i++) {
        fake_rx_push(payload, sizeof(payload));
        CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 1);
        CHECK_EQ(len, sizeof(payload));
        CHECK_EQ(mv_rx_ring_release(&g_rx), MV_OK);
    }

    /* 32 releases wrap the read pointer to index 0 with the rollover bit
     * cleared; the 33rd lands on index 1.  Firmware's pointer wrapped too. */
    CHECK_EQ(g_rx.rdptr, 1u);
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4], 1u);
    CHECK_EQ(g_rx.received, (uint32_t)MV_RX_RING_SIZE + 1u);
    CHECK_EQ(g_rx.errors, 0u);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
}

TEST_CASE(data_rx_bad_descriptor_length)
{
    uint8_t payload[10];
    const uint8_t *frame = NULL;
    size_t len = 0;

    setup();
    fill_frame(payload, sizeof(payload));
    fake_rx_push(payload, sizeof(payload));

    /* Descriptor claims less than the interface header fits. */
    mv_pfu_desc_set(g_rx_desc, (uint16_t)(MV_BD_SOP | MV_BD_EOP), 0,
                    MV_RX_BUF_SIZE, 2, FAKE_RX_BUFS_PADDR);

    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), MV_EBADMSG);
    CHECK_EQ(g_rx.errors, 1u);
    CHECK_EQ(g_rx.dropped, 1u);
    CHECK_EQ(g_rx.received, 0u);
    /* Recycled and advanced before returning, so the ring cannot wedge. */
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)(MV_BD_RX_ROLLOVER | 1u));
    CHECK_EQ(mv_pfu_desc_len(g_rx_desc), (uint16_t)MV_RX_BUF_SIZE);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);

    /* ... and the same for a length past the mapped buffer. */
    fake_rx_push(payload, sizeof(payload));
    mv_pfu_desc_set(g_rx_desc + MV_PFU_DESC_SIZE,
                    (uint16_t)(MV_BD_SOP | MV_BD_EOP), 0,
                    MV_RX_BUF_SIZE, 5000, FAKE_RX_BUFS_PADDR + MV_RX_BUF_SIZE);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), MV_EBADMSG);
    CHECK_EQ(g_rx.errors, 2u);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
}

TEST_CASE(data_rx_bad_type)
{
    uint8_t payload[10];
    const uint8_t *frame = NULL;
    size_t len = 0;

    setup();
    fill_frame(payload, sizeof(payload));
    fake_rx_push_raw(MV_TYPE_CMD, payload, sizeof(payload), 0);

    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), MV_EBADMSG);
    CHECK_EQ(g_rx.errors, 1u);
    CHECK_EQ(g_rx.dropped, 1u);
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)(MV_BD_RX_ROLLOVER | 1u));
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
}

TEST_CASE(data_rx_short_header)
{
    const uint8_t *frame = NULL;
    size_t len = 0;

    setup();

    /* total length 3 cannot even hold the 4-byte interface header. */
    fake_rx_push_raw(MV_TYPE_DATA, NULL, 0, 3);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), MV_EBADMSG);
    CHECK_EQ(g_rx.errors, 1u);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
}

TEST_CASE(data_rx_header_only)
{
    const uint8_t *frame = NULL;
    size_t len = 0;

    setup();

    /* A frame exactly as long as the header carries no Ethernet frame; the
     * reference rejects rx_len <= intf_hdr_len (pcie.c:1572). */
    fake_rx_push_raw(MV_TYPE_DATA, NULL, 0, MV_INTF_HDR_LEN);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), MV_EBADMSG);
    CHECK_EQ(g_rx.errors, 1u);
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
}

TEST_CASE(data_rx_longer_than_descriptor)
{
    uint8_t payload[100];
    const uint8_t *frame = NULL;
    size_t len = 0;

    setup();
    fill_frame(payload, sizeof(payload));
    fake_rx_push(payload, sizeof(payload));

    /* Descriptor is large enough for the header but too small for the frame
     * the interface header declares. */
    mv_pfu_desc_set(g_rx_desc, (uint16_t)(MV_BD_SOP | MV_BD_EOP), 0, 20, 20,
                    FAKE_RX_BUFS_PADDR);

    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), MV_EBADMSG);
    CHECK_EQ(g_rx.errors, 1u);
    CHECK_EQ(g_regs[MV_REG_WR_DATA_PTR_Q0_Q1 / 4],
             (uint32_t)(MV_BD_RX_ROLLOVER | 1u));
    CHECK_EQ(mv_rx_next(&g_rx, &frame, &len), 0);
}
