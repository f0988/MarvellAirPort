/*
 * MarvellAirPort - firmware download tests against a simulated boot helper.
 *
 * The fake card implements the register protocol exactly as the 8897 boot
 * helper does: it advertises how many bytes it will take next, acknowledges
 * each doorbell by clearing the doorbell bit, reports CRC failures by setting
 * bit 0 of the advertised length, and advertises zero once it is satisfied.
 * A download loop that works here is doing the same handshake the hardware
 * requires.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_fwdl.h"
#include "marvell/mv_hw.h"
#include "marvell/mv_pcie.h"
#include "marvell/mv_types.h"

#define FAKE_MAX_CHUNK  2304
#define FAKE_BUF_SIZE   4096

typedef struct fake_card {
    uint32_t regs[0x1000 / 4];
    uint8_t host_mem[FAKE_BUF_SIZE];
    uint64_t host_base;
    size_t host_size;
    const uint8_t *image;
    size_t image_len;
    size_t consumed;
    uint32_t pending;
    uint32_t host_len_written;
    uint64_t host_addr;
    int doorbells;
    int transfer_index;
    int crc_at_transfer;
    int crc_always;
    int crc_fired;
    int stall_doorbell;
    int protocol_error;
    int data_mismatch;
    int delay_us_calls;
    int delay_ms_calls;
    int fw_status_after;
    int fw_status_reads;
} fake_card_t;

static void card_reset(fake_card_t *c, const uint8_t *image, size_t len)
{
    mv_memset(c, 0, sizeof(*c));
    c->host_base = 0x10000;
    c->host_size = sizeof(c->host_mem);
    c->image = image;
    c->image_len = len;
    c->pending = (uint32_t)(len < FAKE_MAX_CHUNK ? len : FAKE_MAX_CHUNK);
    c->host_len_written = 0xffffffffu;
    /* The helper advertises its first request before the host polls. */
    c->regs[MV_REG_CMD_SIZE >> 2] = c->pending;
}

static mv_status_t card_read(void *ctx, uint32_t reg, uint32_t *val)
{
    fake_card_t *c = (fake_card_t *)ctx;

    switch (reg) {
    case MV_REG_CPU_INT_STATUS:
        *val = c->stall_doorbell ? MV_CPU_INTR_DOOR_BELL : 0;
        return MV_OK;
    case MV_REG_FW_STATUS:
        c->fw_status_reads++;
        *val = (c->fw_status_reads >= c->fw_status_after)
                   ? MV_FW_READY_COOKIE
                   : 0;
        return MV_OK;
    default:
        *val = c->regs[(reg & 0xfff) >> 2];
        return MV_OK;
    }
}

static void card_do_transfer(fake_card_t *c)
{
    uint32_t declared = c->pending;
    uint32_t padded = (declared + MV_FW_DNLD_BLOCK - 1) / MV_FW_DNLD_BLOCK *
                      MV_FW_DNLD_BLOCK;
    uint32_t chunk;

    c->transfer_index++;

    if (declared != 0 &&
        (c->crc_always || (!c->crc_fired &&
                         c->transfer_index == c->crc_at_transfer))) {
        c->crc_fired = 1;
        /* Report a CRC error: same length with bit 0 set.  Nothing is
         * consumed. */
        c->regs[MV_REG_CMD_SIZE >> 2] = declared | 1u;
        return;
    }

    if (declared == 0) {
        c->protocol_error = 1;
        return;
    }

    if (c->host_len_written != padded)
        c->protocol_error = 1;

    if (c->host_addr != c->host_base || c->host_addr == 0)
        c->protocol_error = 1;

    chunk = declared;
    if (chunk > c->image_len - c->consumed)
        chunk = (uint32_t)(c->image_len - c->consumed);

    if (mv_memcmp(c->host_mem, c->image + c->consumed, chunk) != 0)
        c->data_mismatch = 1;

    c->consumed += chunk;
    c->doorbells++;

    if (c->consumed >= c->image_len)
        c->pending = 0;
    else
        c->pending = (uint32_t)((c->image_len - c->consumed) < FAKE_MAX_CHUNK
                                    ? (c->image_len - c->consumed)
                                    : FAKE_MAX_CHUNK);

    /* The helper publishes the next request once it has the block. */
    c->regs[MV_REG_CMD_SIZE >> 2] = c->pending;
}

static mv_status_t card_write(void *ctx, uint32_t reg, uint32_t val)
{
    fake_card_t *c = (fake_card_t *)ctx;

    switch (reg) {
    case MV_REG_CMD_ADDR_LO:
        c->host_addr = (c->host_addr & 0xffffffff00000000ull) | val;
        break;
    case MV_REG_CMD_ADDR_HI:
        c->host_addr = (c->host_addr & 0xffffffffull) | ((uint64_t)val << 32);
        break;
    case MV_REG_CMD_SIZE:
        c->host_len_written = val;
        c->regs[reg >> 2] = val;
        break;
    case MV_REG_CPU_INT_EVENT:
        if (val & MV_CPU_INTR_DOOR_BELL)
            card_do_transfer(c);
        break;
    default:
        c->regs[(reg & 0xfff) >> 2] = val;
        break;
    }
    return MV_OK;
}

static mv_status_t card_dma_alloc(void *ctx, size_t size, void **vaddr,
                                  uint64_t *paddr)
{
    fake_card_t *c = (fake_card_t *)ctx;

    if (size > sizeof(c->host_mem))
        return MV_ENOMEM;
    *vaddr = c->host_mem;
    *paddr = c->host_base;
    return MV_OK;
}

static void card_dma_free(void *ctx, size_t size, void *vaddr, uint64_t paddr)
{
    (void)ctx;
    (void)size;
    (void)vaddr;
    (void)paddr;
}

static void card_delay_us(void *ctx, uint32_t us)
{
    fake_card_t *c = (fake_card_t *)ctx;
    (void)us;
    c->delay_us_calls++;
}

static void card_delay_ms(void *ctx, uint32_t ms)
{
    fake_card_t *c = (fake_card_t *)ctx;
    (void)ms;
    c->delay_ms_calls++;
}

static mv_status_t card_pci_read(void *ctx, uint8_t where, uint32_t *val)
{
    (void)ctx;
    (void)where;
    *val = 0;
    return MV_OK;
}

static const mv_hw_ops_t card_ops = {
    card_read, card_write, card_dma_alloc, card_dma_free, card_delay_us,
    card_delay_ms, card_pci_read,
};

/* Builds a Wi-Fi-only image: one CMD_1 block holding `data_len` bytes. */
static size_t build_image(uint8_t *buf, size_t data_len)
{
    size_t i;

    mv_put_le32(buf, MV_FW_CMD_1);
    mv_put_le32(buf + 4, 0x00100000);
    mv_put_le32(buf + 8, (uint32_t)data_len);
    mv_put_le32(buf + 12, 0);
    mv_put_le32(buf + 16, 0);
    for (i = 0; i < data_len; i++)
        buf[MV_FW_BLOCK_HDR + i] = (uint8_t)((i * 7u + 3u) & 0xff);
    return MV_FW_BLOCK_HDR + data_len;
}

TEST_CASE(fwdl_single_block)
{
    uint8_t image[2048];
    size_t len = build_image(image, 1000);
    fake_card_t card;
    mv_hw_t hw;
    mv_fwdl_result_t res;
    mv_fwdl_params_t p;

    mv_fwdl_defaults(&p);
    card_reset(&card, image, len);
    hw.ops = &card_ops;
    hw.ctx = &card;

    CHECK_EQ(mv_fw_download(&hw, image, len, &p, &res), MV_OK);
    CHECK_EQ(res.bytes_sent, len);
    CHECK_EQ(res.transfers, 1);
    CHECK_EQ(res.payload_offset, 0);
    CHECK_EQ(card.consumed, len);
    CHECK_EQ(card.protocol_error, 0);
    CHECK_EQ(card.data_mismatch, 0);
    CHECK_EQ(card.regs[MV_REG_HOST_INT_MASK >> 2], 0);
}

TEST_CASE(fwdl_many_blocks)
{
    static uint8_t image[8192];
    size_t len = build_image(image, 5000);
    fake_card_t card;
    mv_hw_t hw;
    mv_fwdl_result_t res;
    mv_fwdl_params_t p;

    mv_fwdl_defaults(&p);
    card_reset(&card, image, len);
    hw.ops = &card_ops;
    hw.ctx = &card;

    CHECK_EQ(mv_fw_download(&hw, image, len, &p, &res), MV_OK);
    CHECK_EQ(res.bytes_sent, len);
    /* 5000 bytes in <=2304 byte requests -> 3 transfers (2304+2304+412). */
    CHECK_EQ(res.transfers, 3);
    CHECK_EQ(card.consumed, len);
    CHECK_EQ(card.protocol_error, 0);
    CHECK_EQ(card.data_mismatch, 0);
}

TEST_CASE(fwdl_crc_retry)
{
    static uint8_t image[8192];
    size_t len = build_image(image, 5000);
    fake_card_t card;
    mv_hw_t hw;
    mv_fwdl_result_t res;
    mv_fwdl_params_t p;

    mv_fwdl_defaults(&p);
    card_reset(&card, image, len);
    card.crc_at_transfer = 2;
    hw.ops = &card_ops;
    hw.ctx = &card;

    CHECK_EQ(mv_fw_download(&hw, image, len, &p, &res), MV_OK);
    CHECK_EQ(res.bytes_sent, len);
    CHECK_EQ(res.crc_retries, 1);
    /* Three data transfers plus the rejected one. */
    CHECK_EQ(res.transfers, 4);
    CHECK_EQ(card.consumed, len);
    CHECK_EQ(card.data_mismatch, 0);
}

TEST_CASE(fwdl_crc_exhausted)
{
    static uint8_t image[8192];
    size_t len = build_image(image, 5000);
    fake_card_t card;
    mv_hw_t hw;
    mv_fwdl_result_t res;
    mv_fwdl_params_t p;

    mv_fwdl_defaults(&p);
    card_reset(&card, image, len);
    card.crc_always = 1;
    hw.ops = &card_ops;
    hw.ctx = &card;

    CHECK_EQ(mv_fw_download(&hw, image, len, &p, &res), MV_EIO);
    CHECK_EQ(card.consumed, 0);
}

TEST_CASE(fwdl_doorbell_timeout)
{
    uint8_t image[2048];
    size_t len = build_image(image, 1000);
    fake_card_t card;
    mv_hw_t hw;
    mv_fwdl_result_t res;
    mv_fwdl_params_t p;

    mv_fwdl_defaults(&p);
    p.max_poll = 8;
    card_reset(&card, image, len);
    card.stall_doorbell = 1;
    hw.ops = &card_ops;
    hw.ctx = &card;

    CHECK_EQ(mv_fw_download(&hw, image, len, &p, &res), MV_ETIMEDOUT);
}

TEST_CASE(fwdl_bad_image)
{
    uint8_t image[64];
    fake_card_t card;
    mv_hw_t hw;
    mv_fwdl_result_t res;
    mv_fwdl_params_t p;

    mv_fwdl_defaults(&p);
    mv_memset(image, 0x11, sizeof(image));
    card_reset(&card, image, sizeof(image));
    hw.ops = &card_ops;
    hw.ctx = &card;

    /* Unknown download command. */
    CHECK_EQ(mv_fw_download(&hw, image, sizeof(image), &p, &res), MV_EBADMSG);
    /* Empty image. */
    CHECK_EQ(mv_fw_download(&hw, image, 0, &p, &res), MV_EINVAL);
}

TEST_CASE(fwdl_wait_ready)
{
    uint8_t image[512];
    fake_card_t card;
    mv_hw_t hw;

    mv_memset(image, 0, sizeof(image));
    card_reset(&card, image, 0);
    hw.ops = &card_ops;
    hw.ctx = &card;

    card.fw_status_after = 3;
    CHECK_EQ(mv_fw_wait_ready(&hw, 1, 10), MV_OK);
    CHECK_EQ(card.regs[MV_REG_DRV_RDY >> 2], MV_FW_READY_COOKIE);
    CHECK_EQ(card.regs[MV_REG_HOST_INT_STATUS_MASK >> 2], MV_HOST_INTR_MASK);

    card.fw_status_after = 1000;
    CHECK_EQ(mv_fw_wait_ready(&hw, 1, 5), MV_ETIMEDOUT);
}
