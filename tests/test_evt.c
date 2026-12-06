/*
 * MarvellAirPort - event ring tests against a simulated firmware side.
 *
 * The simulated firmware owns the write pointer and the descriptor lengths
 * exactly as the 8897 does: it writes the frame, updates the descriptor, then
 * advances MV_REG_EVT_WRPTR.  The host side is the code under test.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>

#include "marvell/mv_evt.h"
#include "marvell/mv_mlan.h"
#include "mv_test.h"

#define FAKE_REG_WORDS 0x1000u

static uint32_t g_regs[FAKE_REG_WORDS / 4];
static uint8_t g_desc[MV_EVT_RING_SIZE * MV_EVT_DESC_SIZE];
static uint8_t g_frames[MV_EVT_RING_SIZE * MV_EVT_BUF_SIZE];
static uint32_t g_wrptr;
static int g_ack_count;

#define FAKE_FRAMES_PADDR 0x00200000ull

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
    if (reg == MV_REG_CPU_INT_EVENT && val == MV_CPU_INTR_EVENT_DONE)
        g_ack_count++;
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
    (void)where;
    *val = 0;
    return MV_OK;
}

static const mv_hw_ops_t g_fake_ops = {
    fake_read, fake_write, fake_dma_alloc, fake_dma_free, fake_delay_us,
    fake_delay_ms, fake_pci_read,
};

static void fake_reset(void)
{
    memset(g_regs, 0, sizeof(g_regs));
    memset(g_desc, 0, sizeof(g_desc));
    memset(g_frames, 0, sizeof(g_frames));
    g_wrptr = 0;
    g_ack_count = 0;
}

static mv_hw_t fake_hw(void)
{
    mv_hw_t hw;

    hw.ops = &g_fake_ops;
    hw.ctx = NULL;
    return hw;
}

/* Firmware side: place one event at the current write slot. */
static void fake_push_raw(uint16_t type, uint32_t cause, const uint8_t *body,
                          size_t body_len, uint16_t total_override)
{
    uint32_t index = g_wrptr & MV_EVT_PTR_MASK;
    uint8_t *frame = g_frames + (size_t)index * MV_EVT_BUF_SIZE;
    uint16_t total = (uint16_t)(MV_EVT_MIN_FRAME + body_len);

    if (total_override != 0)
        total = total_override;

    mv_intf_hdr_write(frame, total, type);
    mv_put_le32(frame + MV_EVT_HDR_LEN, cause);
    if (body != NULL && body_len != 0)
        memcpy(frame + MV_EVT_MIN_FRAME, body, body_len);

    mv_evt_desc_set(g_desc + (size_t)index * MV_EVT_DESC_SIZE, 0, total,
                    FAKE_FRAMES_PADDR + (uint64_t)index * MV_EVT_BUF_SIZE);
    g_wrptr = mv_evt_ptr_advance(g_wrptr);
    g_regs[MV_REG_EVT_WRPTR / 4] = g_wrptr;
}

static void fake_push(uint32_t cause, const uint8_t *body, size_t body_len)
{
    fake_push_raw(MV_TYPE_EVENT, cause, body, body_len, 0);
}

static mv_evt_ring_t g_ring;

static void init_ring(void)
{
    mv_hw_t hw = fake_hw();

    CHECK_EQ(mv_evt_ring_init(&g_ring, &hw, g_desc, g_frames,
                              FAKE_FRAMES_PADDR),
             MV_OK);
}

TEST_CASE(evt_init)
{
    uint32_t rdptr;
    unsigned i;

    fake_reset();
    init_ring();

    rdptr = g_regs[MV_REG_EVT_RDPTR / 4];
    CHECK_EQ(rdptr, (uint32_t)MV_BD_EVT_ROLLOVER);

    for (i = 0; i < MV_EVT_RING_SIZE; i++) {
        const uint8_t *d = g_desc + i * MV_EVT_DESC_SIZE;
        CHECK_EQ(mv_evt_desc_len(d), (uint16_t)MV_EVT_BUF_SIZE);
        CHECK_EQ(mv_evt_desc_flags(d), 0u);
        CHECK_EQ(mv_evt_desc_paddr(d),
                 FAKE_FRAMES_PADDR + (uint64_t)i * MV_EVT_BUF_SIZE);
    }
    CHECK_EQ(g_ring.in_flight, 0);
}

TEST_CASE(evt_empty_acks_event_done)
{
    mv_evt_t evt;

    fake_reset();
    init_ring();

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 0);
    CHECK_EQ(g_ack_count, 1);
    CHECK_EQ(g_regs[MV_REG_CPU_INT_EVENT / 4],
             (uint32_t)MV_CPU_INTR_EVENT_DONE);
    CHECK_EQ(g_ring.events, 0u);
}

TEST_CASE(evt_single_event)
{
    static const uint8_t body[3] = { 0xaa, 0xbb, 0xcc };
    mv_evt_t evt;

    fake_reset();
    init_ring();
    fake_push(MV_EVT_SCAN_COMPLETE, body, sizeof(body));

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 1);
    CHECK_EQ(evt.id, (uint32_t)MV_EVT_SCAN_COMPLETE);
    CHECK_EQ(evt.cause, (uint32_t)MV_EVT_SCAN_COMPLETE);
    CHECK_EQ(evt.body_len, sizeof(body));
    CHECK_EQ(evt.body[0], 0xaa);
    CHECK_EQ(evt.body[1], 0xbb);
    CHECK_EQ(evt.body[2], 0xcc);
    CHECK_EQ(g_ring.events, 1u);

    /* The read pointer must not move until the caller releases the buffer. */
    CHECK_EQ(g_regs[MV_REG_EVT_RDPTR / 4], (uint32_t)MV_BD_EVT_ROLLOVER);

    CHECK_EQ(mv_evt_ring_release(&g_ring), MV_OK);
    CHECK_EQ(g_regs[MV_REG_EVT_RDPTR / 4],
             (uint32_t)(MV_BD_EVT_ROLLOVER | 1));
    CHECK_EQ(g_ring.in_flight, 0);

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 0);
}

TEST_CASE(evt_busy_until_released)
{
    mv_evt_t evt;

    fake_reset();
    init_ring();
    fake_push(MV_EVT_DEAUTHENTICATED, NULL, 0);
    fake_push(MV_EVT_DISASSOCIATED, NULL, 0);

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 1);
    CHECK_EQ(evt.id, (uint32_t)MV_EVT_DEAUTHENTICATED);

    /* A second fetch before the release must not steal the next event. */
    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), MV_EAGAIN);
    CHECK_EQ(g_ring.events, 1u);

    CHECK_EQ(mv_evt_ring_release(&g_ring), MV_OK);
    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 1);
    CHECK_EQ(evt.id, (uint32_t)MV_EVT_DISASSOCIATED);
    CHECK_EQ(mv_evt_ring_release(&g_ring), MV_OK);
}

TEST_CASE(evt_release_without_inflight)
{
    fake_reset();
    init_ring();

    CHECK_EQ(mv_evt_ring_release(&g_ring), MV_OK);
    CHECK_EQ(g_regs[MV_REG_EVT_RDPTR / 4], (uint32_t)MV_BD_EVT_ROLLOVER);
}

TEST_CASE(evt_wrap_around)
{
    mv_evt_t evt;
    unsigned i;
    uint32_t rdptr;

    fake_reset();
    init_ring();

    /* Firmware may not run more than one ring ahead, so push and drain in
     * lockstep; the point is that the ninth event lands at index 0 again. */
    for (i = 0; i < MV_EVT_RING_SIZE + 1; i++) {
        fake_push(MV_EVT_PS_AWAKE + i, NULL, 0);
        CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 1);
        CHECK_EQ(evt.id, (uint32_t)(MV_EVT_PS_AWAKE + i));
        CHECK_EQ(mv_evt_ring_release(&g_ring), MV_OK);
    }

    /* Eight events wrapped the read pointer back to index 0, rollover clear. */
    rdptr = g_regs[MV_REG_EVT_RDPTR / 4];
    CHECK_EQ(rdptr & MV_EVT_PTR_MASK, 1u);
    CHECK_EQ(rdptr & MV_BD_EVT_ROLLOVER, 0u);

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 0);
    CHECK_EQ(g_ring.events, MV_EVT_RING_SIZE + 1u);
    CHECK_EQ(g_ring.errors, 0u);
}

TEST_CASE(evt_full_ring)
{
    mv_evt_t evt;
    unsigned i;
    int pending = 0;

    fake_reset();
    init_ring();

    for (i = 0; i < MV_EVT_RING_SIZE; i++)
        fake_push(MV_EVT_ADDBA, NULL, 0);

    /* A full ring wraps exactly onto the read pointer: still pending. */
    CHECK_EQ(mv_evt_ring_pending(&g_ring, &pending), MV_OK);
    CHECK_EQ(pending, 1);

    for (i = 0; i < MV_EVT_RING_SIZE; i++) {
        CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 1);
        CHECK_EQ(mv_evt_ring_release(&g_ring), MV_OK);
    }

    CHECK_EQ(mv_evt_ring_pending(&g_ring, &pending), MV_OK);
    CHECK_EQ(pending, 0);
    CHECK_EQ(g_ring.errors, 0u);
}

TEST_CASE(evt_bad_type_recycled)
{
    mv_evt_t evt;
    static const uint8_t body[2] = { 1, 2 };

    fake_reset();
    init_ring();
    fake_push_raw(MV_TYPE_CMD, MV_EVT_SCAN_COMPLETE, body, sizeof(body), 0);

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), MV_EBADMSG);
    CHECK_EQ(g_ring.errors, 1u);
    CHECK_EQ(g_ring.events, 0u);

    /* The descriptor was recycled and the pointer advanced, so no wedge. */
    CHECK_EQ(g_regs[MV_REG_EVT_RDPTR / 4],
             (uint32_t)(MV_BD_EVT_ROLLOVER | 1));
    CHECK_EQ(mv_evt_desc_len(g_desc), (uint16_t)MV_EVT_BUF_SIZE);
    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), 0);
}

TEST_CASE(evt_bad_descriptor_length)
{
    mv_evt_t evt;

    fake_reset();
    init_ring();
    fake_push(MV_EVT_LINK_LOST, NULL, 0);
    mv_evt_desc_set(g_desc, 0, 4, FAKE_FRAMES_PADDR);

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), MV_EBADMSG);
    CHECK_EQ(g_ring.errors, 1u);
    CHECK_EQ(g_regs[MV_REG_EVT_RDPTR / 4],
             (uint32_t)(MV_BD_EVT_ROLLOVER | 1));
}

TEST_CASE(evt_truncated_header)
{
    mv_evt_t evt;

    fake_reset();
    init_ring();
    fake_push_raw(MV_TYPE_EVENT, MV_EVT_FW_DUMP, NULL, 0, 6);

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), MV_EBADMSG);
    CHECK_EQ(g_ring.errors, 1u);
}

TEST_CASE(evt_frame_longer_than_descriptor)
{
    mv_evt_t evt;
    static const uint8_t body[8] = { 0 };

    fake_reset();
    init_ring();
    fake_push(MV_EVT_HS_ACT_REQ, body, sizeof(body));

    /* Claim a descriptor shorter than the frame's own length field. */
    mv_evt_desc_set(g_desc, 0, 10, FAKE_FRAMES_PADDR);

    CHECK_EQ(mv_evt_ring_next(&g_ring, &evt), MV_EBADMSG);
    CHECK_EQ(g_ring.errors, 1u);
}
