/*
 * MarvellAirPort - command transport tests against a simulated 8897.
 *
 * The fake card implements just enough of the CMDRSP protocol to exercise the
 * host side: it decodes the doorbell, reads the command out of host memory
 * through the address registers, writes a response into the response buffer,
 * publishes its length and raises the command-done interrupt.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_dev.h"

#define FAKE_MEM_SIZE   8192u
#define FAKE_MEM_PADDR  0x20000u

typedef struct fake_card {
    uint32_t regs[0x1000 / 4];
    uint8_t mem[FAKE_MEM_SIZE];

    /* Observations of the last command. */
    uint32_t last_total_len;
    uint32_t last_intf_total;
    uint16_t last_intf_type;
    uint16_t last_cmd;
    uint16_t last_cmd_size;
    uint16_t last_seq;
    uint16_t last_body_len;
    uint8_t last_body[64];
    uint32_t commands;

    /* Fault injection. */
    int drop_response;
    int force_wrong_cmd;
    uint16_t force_result;
    uint16_t response_body_len;
} fake_card_t;

static uint8_t *fake_at(fake_card_t *c, uint64_t paddr, uint32_t len)
{
    if (paddr < FAKE_MEM_PADDR)
        return NULL;
    if (paddr - FAKE_MEM_PADDR + len > FAKE_MEM_SIZE)
        return NULL;
    return c->mem + (paddr - FAKE_MEM_PADDR);
}

static void fake_process(fake_card_t *c)
{
    uint64_t cmd_pa, rsp_pa;
    uint8_t *cmd, *rsp;
    uint32_t len;
    uint32_t rsp_total;
    uint16_t cmd_id, cmd_size, seq, result;

    cmd_pa = (uint64_t)c->regs[MV_REG_CMD_ADDR_LO >> 2] |
             ((uint64_t)c->regs[MV_REG_CMD_ADDR_HI >> 2] << 32);
    rsp_pa = (uint64_t)c->regs[MV_REG_CMDRSP_ADDR_LO >> 2] |
             ((uint64_t)c->regs[MV_REG_CMDRSP_ADDR_HI >> 2] << 32);
    len = c->regs[MV_REG_CMD_SIZE >> 2];

    cmd = fake_at(c, cmd_pa, len);
    rsp = fake_at(c, rsp_pa, 1024);
    if (cmd == NULL || rsp == NULL || len < 12)
        return;

    c->commands++;
    c->last_total_len = len;
    c->last_intf_total = mv_intf_hdr_len(cmd);
    c->last_intf_type = mv_intf_hdr_type(cmd);
    cmd_id = mv_get_le16(cmd + 4);
    cmd_size = mv_get_le16(cmd + 6);
    seq = mv_get_le16(cmd + 8);
    c->last_cmd = cmd_id;
    c->last_cmd_size = cmd_size;
    c->last_seq = seq;
    c->last_body_len = (uint16_t)(len - 12);
    if (c->last_body_len > sizeof(c->last_body))
        c->last_body_len = sizeof(c->last_body);
    mv_memcpy(c->last_body, cmd + 12, c->last_body_len);

    if (c->drop_response)
        return;

    result = c->force_result;
    rsp_total = 4u + 8u + c->response_body_len;
    mv_intf_hdr_write(rsp, (uint16_t)rsp_total, MV_TYPE_CMD);
    mv_cmd_hdr_write(rsp + 4,
                     (uint16_t)((c->force_wrong_cmd ? (cmd_id ^ 0x0f)
                                                    : cmd_id) |
                                MV_CMD_RET_BIT),
                     (uint16_t)(8u + c->response_body_len), seq);
    mv_put_le16(rsp + 10, result);
    if (c->response_body_len != 0)
        mv_memcpy(rsp + 12, cmd + 12,
                  c->response_body_len < c->last_body_len
                      ? c->response_body_len
                      : c->last_body_len);

    c->regs[MV_REG_CMD_SIZE >> 2] = rsp_total;
    c->regs[MV_REG_HOST_INT_STATUS >> 2] |= MV_HOST_INTR_CMD_DONE;
}

static mv_status_t fake_reg_read(void *ctx, uint32_t reg, uint32_t *val)
{
    fake_card_t *c = (fake_card_t *)ctx;

    if (reg > 0xFFC || (reg & 3u) != 0)
        return MV_EINVAL;
    *val = c->regs[reg >> 2];
    return MV_OK;
}

static mv_status_t fake_reg_write(void *ctx, uint32_t reg, uint32_t val)
{
    fake_card_t *c = (fake_card_t *)ctx;

    if (reg > 0xFFC || (reg & 3u) != 0)
        return MV_EINVAL;

    if (reg == MV_REG_HOST_INT_STATUS) {
        /* Acknowledge is write-0-to-clear: mwifiex writes ~status, so a
         * pending bit receives 0 and is cleared while 1s are preserved. */
        c->regs[reg >> 2] &= val;
        return MV_OK;
    }

    c->regs[reg >> 2] = val;

    if (reg == MV_REG_CPU_INT_EVENT && (val & 0x02u) != 0)
        fake_process(c);

    return MV_OK;
}

static void fake_delay_us(void *ctx, uint32_t us)
{
    (void)ctx;
    (void)us;
}

static mv_status_t fake_dma_alloc(void *ctx, size_t size, void **vaddr,
                                  uint64_t *paddr)
{
    (void)ctx;
    (void)size;
    (void)vaddr;
    (void)paddr;
    return MV_ENOTSUP;
}

static void fake_dma_free(void *ctx, size_t size, void *vaddr, uint64_t paddr)
{
    (void)ctx;
    (void)size;
    (void)vaddr;
    (void)paddr;
}

static mv_status_t fake_pci_read(void *ctx, uint8_t where, uint32_t *val)
{
    (void)ctx;
    (void)where;
    *val = 0;
    return MV_OK;
}

static fake_card_t g_card;
static mv_hw_t g_hw;
static mv_dev_t g_dev;
/* The command and response buffers must live in the card's memory model:
 * the fake firmware reads them through the address registers. */
#define FAKE_CMD_OFF  0u
#define FAKE_RSP_OFF  4096u
static uint8_t g_rsp[512];

static void dev_setup(void)
{
    static const mv_hw_ops_t ops = {
        fake_reg_read, fake_reg_write, fake_dma_alloc, fake_dma_free,
        fake_delay_us, NULL, fake_pci_read,
    };

    mv_memset(&g_card, 0, sizeof(g_card));
    g_card.response_body_len = 4;
    g_hw.ops = &ops;
    g_hw.ctx = &g_card;
    CHECK_EQ(mv_dev_init(&g_dev, &g_hw, g_card.mem + FAKE_CMD_OFF,
                         FAKE_MEM_PADDR + FAKE_CMD_OFF, FAKE_RSP_OFF,
                         g_card.mem + FAKE_RSP_OFF,
                         FAKE_MEM_PADDR + FAKE_RSP_OFF,
                         FAKE_MEM_SIZE - FAKE_RSP_OFF),
             MV_OK);
    g_dev.poll_us = 10;
    g_dev.timeout_ms = 50;
}

TEST_CASE(dev_send_ok)
{
    static const uint8_t body[4] = {0x01, 0x00, 0xaa, 0x55};
    uint32_t rsp_len = 0;
    mv_cmd_hdr_t hdr;

    dev_setup();
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_RSSI_INFO, body, sizeof(body), g_rsp,
                         sizeof(g_rsp), &rsp_len),
             MV_OK);

    /* The card saw a well formed command. */
    CHECK_EQ(g_card.commands, 1u);
    CHECK_EQ(g_card.last_intf_total, 12u + sizeof(body));
    CHECK_EQ(g_card.last_intf_type, MV_TYPE_CMD);
    CHECK_EQ(g_card.last_cmd, MV_CMD_RSSI_INFO);
    CHECK_EQ(g_card.last_cmd_size, 8u + sizeof(body));
    CHECK_EQ(g_card.last_body_len, sizeof(body));
    CHECK_MEM(g_card.last_body, body, sizeof(body));

    /* The response frame starts at the firmware command header. */
    CHECK_EQ(rsp_len, 8u + 4u);  /* command header + echoed body */
    mv_cmd_hdr_read(g_rsp, &hdr);
    CHECK_EQ(hdr.command & MV_CMD_ID_MASK, MV_CMD_RSSI_INFO);
    CHECK_EQ((hdr.command & MV_CMD_RET_BIT) != 0, 1);
    CHECK_EQ(hdr.size, 8u + 4u);
    CHECK_EQ(hdr.result, 0u);
    CHECK_EQ(g_dev.stats.cmds_sent, 1u);
    CHECK_EQ(g_dev.stats.bad_responses, 0u);

    /* The interrupt was acknowledged and the response address released. */
    CHECK_EQ(g_card.regs[MV_REG_HOST_INT_STATUS >> 2] & MV_HOST_INTR_CMD_DONE,
             0u);
    CHECK_EQ(g_card.regs[MV_REG_CMDRSP_ADDR_LO >> 2], 0u);
}

TEST_CASE(dev_sequence_numbers)
{
    static const uint8_t body[2] = {0x00, 0x00};

    dev_setup();
    mv_dev_set_bss(&g_dev, 0, 0);
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_RSSI_INFO, body, sizeof(body), g_rsp,
                         sizeof(g_rsp), NULL),
             MV_OK);
    CHECK_EQ(g_card.last_seq & 0x00ff, 0u);
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_RSSI_INFO, body, sizeof(body), g_rsp,
                         sizeof(g_rsp), NULL),
             MV_OK);
    CHECK_EQ(g_card.last_seq & 0x00ff, 1u);

    /* A different BSS keeps its own counter. */
    mv_dev_set_bss(&g_dev, 0, 1);
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_RSSI_INFO, body, sizeof(body), g_rsp,
                         sizeof(g_rsp), NULL),
             MV_OK);
    CHECK_EQ(g_card.last_seq & 0x00ff, 0u);
    CHECK_EQ((g_card.last_seq >> 8) & 0x0f, 1u);

    /* Back on the first BSS the counter continued. */
    mv_dev_set_bss(&g_dev, 0, 0);
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_RSSI_INFO, body, sizeof(body), g_rsp,
                         sizeof(g_rsp), NULL),
             MV_OK);
    CHECK_EQ(g_card.last_seq & 0x00ff, 2u);
}

TEST_CASE(dev_fw_error)
{
    static const uint8_t body[2] = {0x00, 0x00};

    dev_setup();
    g_card.force_result = 0x1234;
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_MAC_CONTROL, body, sizeof(body),
                         g_rsp, sizeof(g_rsp), NULL),
             MV_EIO);
    CHECK_EQ(g_dev.stats.fw_errors, 1u);
}

TEST_CASE(dev_bad_response)
{
    static const uint8_t body[2] = {0x00, 0x00};

    dev_setup();
    g_card.force_wrong_cmd = 1;
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_MAC_CONTROL, body, sizeof(body),
                         g_rsp, sizeof(g_rsp), NULL),
             MV_EBADMSG);
    CHECK_EQ(g_dev.stats.bad_responses, 1u);
}

TEST_CASE(dev_timeout)
{
    static const uint8_t body[2] = {0x00, 0x00};

    dev_setup();
    g_dev.timeout_ms = 1;
    g_card.drop_response = 1;
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_MAC_CONTROL, body, sizeof(body),
                         g_rsp, sizeof(g_rsp), NULL),
             MV_ETIMEDOUT);
    CHECK_EQ(g_dev.stats.cmd_timeouts, 1u);
}

TEST_CASE(dev_oversize)
{
    static uint8_t big[MV_MLAN_MAX_CMD];

    dev_setup();
    mv_memset(big, 0, sizeof(big));
    /* One byte too many for a maximal frame. */
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_MAC_CONTROL, big,
                         (uint16_t)(MV_MLAN_MAX_CMD - 11), g_rsp,
                         sizeof(g_rsp), NULL),
             MV_ENOSPC);
    CHECK_EQ(g_card.commands, 0u);
}

TEST_CASE(dev_late_interrupt)
{
    static const uint8_t body[2] = {0x00, 0x00};

    dev_setup();
    /* A stale completion bit from a previous command must not be consumed. */
    g_card.regs[MV_REG_HOST_INT_STATUS >> 2] = MV_HOST_INTR_CMD_DONE;
    CHECK_EQ(mv_dev_send(&g_dev, MV_CMD_RSSI_INFO, body, sizeof(body), g_rsp,
                         sizeof(g_rsp), NULL),
             MV_OK);
    CHECK_EQ(g_card.commands, 1u);
    CHECK_EQ(g_dev.stats.bad_responses, 0u);
}
