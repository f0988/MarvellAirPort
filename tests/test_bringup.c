/*
 * MarvellAirPort - bring-up sequence tests.
 *
 * The fake card logs every command it receives and echoes the command body
 * back as the response body, which is exactly what a GET_HW_SPEC exchange
 * looks like to the host (the firmware fills the 63-byte body it was given)
 * and is harmless for the empty-bodied commands.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_bringup.h"

#define FAKE_MEM_SIZE   8192u
#define FAKE_MEM_PADDR  0x20000u
#define FAKE_CMD_OFF    0u
#define FAKE_RSP_OFF    4096u
#define LOG_MAX         8

typedef struct log_entry {
    uint16_t cmd;
    uint16_t body_len;
    uint8_t body[80];
} log_entry_t;

typedef struct fake_card {
    uint32_t regs[0x1000 / 4];
    uint8_t mem[FAKE_MEM_SIZE];

    log_entry_t log[LOG_MAX];
    uint32_t    logged;

    /* Fault injection: fail the n-th command (1-based), 0 = never. */
    uint32_t fail_at;
    uint16_t fail_result;
} fake_card_t;

static fake_card_t g_card;
static mv_hw_t g_hw;
static mv_dev_t g_dev;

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
    uint32_t len, rsp_total;
    uint16_t cmd_id, cmd_size, seq, result;
    uint16_t body_len;

    cmd_pa = (uint64_t)c->regs[MV_REG_CMD_ADDR_LO >> 2] |
             ((uint64_t)c->regs[MV_REG_CMD_ADDR_HI >> 2] << 32);
    rsp_pa = (uint64_t)c->regs[MV_REG_CMDRSP_ADDR_LO >> 2] |
             ((uint64_t)c->regs[MV_REG_CMDRSP_ADDR_HI >> 2] << 32);
    len = c->regs[MV_REG_CMD_SIZE >> 2];

    cmd = fake_at(c, cmd_pa, len);
    rsp = fake_at(c, rsp_pa, 1024);
    if (cmd == NULL || rsp == NULL || len < 12)
        return;

    cmd_id = mv_get_le16(cmd + 4);
    cmd_size = mv_get_le16(cmd + 6);
    seq = mv_get_le16(cmd + 8);
    body_len = (uint16_t)(len - 12);

    if (c->logged < LOG_MAX) {
        log_entry_t *e = &c->log[c->logged];
        e->cmd = cmd_id;
        e->body_len = body_len;
        mv_memset(e->body, 0, sizeof(e->body));
        if (body_len > sizeof(e->body))
            body_len = (uint16_t)sizeof(e->body);
        mv_memcpy(e->body, cmd + 12, body_len);
    }
    c->logged++;

    result = 0;
    if (c->fail_at != 0 && c->logged == c->fail_at)
        result = c->fail_result;

    rsp_total = 4u + 8u + (uint32_t)(len - 12);
    mv_intf_hdr_write(rsp, (uint16_t)rsp_total, MV_TYPE_CMD);
    mv_cmd_hdr_write(rsp + 4, (uint16_t)(cmd_id | MV_CMD_RET_BIT),
                     (uint16_t)(8u + (len - 12)), seq);
    mv_put_le16(rsp + 10, result);
    mv_memcpy(rsp + 12, cmd + 12, len - 12);
    (void)cmd_size;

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
        /* Write-0-to-clear, like the hardware (mwifiex writes ~status). */
        c->regs[reg >> 2] &= val;
        return MV_OK;
    }

    c->regs[reg >> 2] = val;

    if (reg == MV_REG_CPU_INT_EVENT && (val & MV_CPU_INTR_DOOR_BELL) != 0)
        fake_process(c);

    return MV_OK;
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

static void fake_delay_us(void *ctx, uint32_t us)
{
    (void)ctx;
    (void)us;
}

static mv_status_t fake_pci_read(void *ctx, uint8_t where, uint32_t *val)
{
    (void)ctx;
    (void)where;
    *val = 0;
    return MV_OK;
}

static void bringup_setup(void)
{
    static const mv_hw_ops_t ops = {
        fake_reg_read, fake_reg_write, fake_dma_alloc, fake_dma_free,
        fake_delay_us, NULL, fake_pci_read,
    };

    mv_memset(&g_card, 0, sizeof(g_card));
    g_hw.ops = &ops;
    g_hw.ctx = &g_card;
    CHECK_EQ(mv_dev_init(&g_dev, &g_hw, g_card.mem + FAKE_CMD_OFF,
                         FAKE_MEM_PADDR + FAKE_CMD_OFF, FAKE_RSP_OFF,
                         g_card.mem + FAKE_RSP_OFF,
                         FAKE_MEM_PADDR + FAKE_RSP_OFF,
                         FAKE_MEM_SIZE - FAKE_RSP_OFF),
             MV_OK);
}

static void fill_cfg(mv_bringup_cfg_t *cfg, uint16_t tx_buf_size)
{
    mv_memset(cfg, 0, sizeof(*cfg));
    cfg->rings.txbd_addr = 0x100000ull;
    cfg->rings.txbd_count = 32;
    cfg->rings.rxbd_addr = 0x102000ull;
    cfg->rings.rxbd_count = 32;
    cfg->rings.evtbd_addr = 0x104000ull;
    cfg->rings.evtbd_count = 8;
    cfg->rings.sleep_cookie_addr = 0x105000ull;
    cfg->tx_buf_size = tx_buf_size;
}

static void body_bringup_sequence(void)
{
    mv_bringup_cfg_t cfg;
    mv_bringup_result_t res;

    bringup_setup();
    fill_cfg(&cfg, 0x8000);

    CHECK_EQ(mv_bringup(&g_dev, &cfg, &res), MV_OK);
    CHECK_EQ(res.steps_done, 6);
    CHECK_EQ(g_card.logged, 6);

    /* Order is part of the contract: descriptors first, MAC_CONTROL last. */
    CHECK_EQ(g_card.log[0].cmd, MV_CMD_PCIE_DESC_DETAILS);
    CHECK_EQ(g_card.log[1].cmd, MV_CMD_FUNC_INIT);
    CHECK_EQ(g_card.log[2].cmd, MV_CMD_GET_HW_SPEC);
    CHECK_EQ(g_card.log[3].cmd, MV_CMD_RECONFIGURE_TX_BUFF);
    CHECK_EQ(g_card.log[4].cmd, MV_CMD_802_11_PS_MODE_ENH);
    CHECK_EQ(g_card.log[5].cmd, MV_CMD_MAC_CONTROL);

    /* 1: the descriptor command carries the three rings and the cookie. */
    CHECK_EQ(g_card.log[0].body_len, 44);
    CHECK_EQ(mv_get_le32(g_card.log[0].body + 0), 0x100000u);
    CHECK_EQ(mv_get_le32(g_card.log[0].body + 4), 0u);
    CHECK_EQ(mv_get_le32(g_card.log[0].body + 8), 32u);
    CHECK_EQ(mv_get_le32(g_card.log[0].body + 12), 0x102000u);
    CHECK_EQ(mv_get_le32(g_card.log[0].body + 20), 32u);
    CHECK_EQ(mv_get_le32(g_card.log[0].body + 24), 0x104000u);
    CHECK_EQ(mv_get_le32(g_card.log[0].body + 32), 8u);
    CHECK_EQ(mv_get_le32(g_card.log[0].body + 36), 0x105000u);

    /* 2: FUNC_INIT has an empty body. */
    CHECK_EQ(g_card.log[1].body_len, 0);

    /* 3: GET_HW_SPEC requests the 63-byte structure, zeroed. */
    CHECK_EQ(g_card.log[2].body_len, 63);

    /* 4: TX buffer size, action SET. */
    CHECK_EQ(g_card.log[3].body_len, 8);
    CHECK_EQ(mv_get_le16(g_card.log[3].body + 0), MV_ACT_GEN_SET);
    CHECK_EQ(mv_get_le16(g_card.log[3].body + 2), 0x8000);

    /* 5: PS disabled by default, station bitmap still named. */
    CHECK_EQ(g_card.log[4].body_len, 4);
    CHECK_EQ(mv_get_le16(g_card.log[4].body + 0), MV_PS_ACTION_DIS_AUTO_PS);
    CHECK_EQ(mv_get_le16(g_card.log[4].body + 2), MV_PS_BITMAP_STA_PS);
    CHECK_EQ(res.ps_action, MV_PS_ACTION_DIS_AUTO_PS);

    /* 6: MAC_CONTROL switches RX and TX on. */
    CHECK_EQ(g_card.log[5].body_len, 4);
    /* The filter has to match the reference's station default (init.c:94-96):
     * Ethernet-II framing and dynamic bandwidth are not decorative, the rings
     * carry Ethernet frames. */
    CHECK_EQ(mv_get_le32(g_card.log[5].body),
             MV_ACT_MAC_RX_ON | MV_ACT_MAC_TX_ON |
             MV_ACT_MAC_ETHERNETII_ENABLE | MV_ACT_MAC_DYNAMIC_BW_ENABLE);
    CHECK_EQ(mv_get_le32(g_card.log[5].body), 0x00010013u);

    /* GET_HW_SPEC response was parsed (echoed zeros here). */
    CHECK_EQ(res.hw_spec.region_code, 0u);
    CHECK_EQ(res.hw_spec.num_of_antenna, 0u);
}

static void body_bringup_ps_enabled(void)
{
    mv_bringup_cfg_t cfg;
    mv_bringup_result_t res;

    bringup_setup();
    fill_cfg(&cfg, 0x1000);
    cfg.enable_sta_ps = 1;

    CHECK_EQ(mv_bringup(&g_dev, &cfg, &res), MV_OK);
    CHECK_EQ(res.ps_action, MV_PS_ACTION_EN_AUTO_PS);
    CHECK_EQ(mv_get_le16(g_card.log[4].body + 0), MV_PS_ACTION_EN_AUTO_PS);
}

static void body_bringup_skips_tx_buff(void)
{
    mv_bringup_cfg_t cfg;
    mv_bringup_result_t res;

    bringup_setup();
    fill_cfg(&cfg, 0u);

    CHECK_EQ(mv_bringup(&g_dev, &cfg, &res), MV_OK);
    CHECK_EQ(res.steps_done, 5);
    CHECK_EQ(g_card.logged, 5);
    /* Without the TX-buffer step the PS command moves up. */
    CHECK_EQ(g_card.log[3].cmd, MV_CMD_802_11_PS_MODE_ENH);
    CHECK_EQ(g_card.log[4].cmd, MV_CMD_MAC_CONTROL);
    CHECK_EQ(res.tx_buf_size, 0);
}

static void body_bringup_aborts_at_failure(void)
{
    mv_bringup_cfg_t cfg;
    mv_bringup_result_t res;

    bringup_setup();
    fill_cfg(&cfg, 0x8000);
    g_card.fail_at = 3;      /* GET_HW_SPEC is rejected by the firmware */
    g_card.fail_result = 0x0009;

    CHECK_EQ(mv_bringup(&g_dev, &cfg, &res), MV_EIO);
    CHECK_EQ(res.steps_done, 2);
    CHECK_EQ(g_card.logged, 3);
    /* Nothing may be sent after a failure, especially not MAC_CONTROL. */
    CHECK_EQ(g_card.log[2].cmd, MV_CMD_GET_HW_SPEC);
}

static void body_bringup_rejects_bad_args(void)
{
    mv_bringup_cfg_t cfg;
    mv_bringup_result_t res;

    bringup_setup();
    fill_cfg(&cfg, 0x8000);

    CHECK_EQ(mv_bringup(NULL, &cfg, &res), MV_EINVAL);
    CHECK_EQ(mv_bringup(&g_dev, NULL, &res), MV_EINVAL);
    CHECK_EQ(g_card.logged, 0);

    cfg.rings.rxbd_count = 0;
    CHECK_EQ(mv_bringup(&g_dev, &cfg, &res), MV_EINVAL);
    cfg.rings.rxbd_count = 32;
    cfg.rings.evtbd_addr = 0;
    CHECK_EQ(mv_bringup(&g_dev, &cfg, &res), MV_EINVAL);
    CHECK_EQ(g_card.logged, 0);

    /* Step names are part of the diagnostics surface. */
    CHECK(mv_strcmp(mv_bringup_step_name(MV_BRINGUP_STEP_MAC_CONTROL),
                    "mac-control") == 0);
}

TEST_CASE(bringup_sequence)
{
    body_bringup_sequence();
}

TEST_CASE(bringup_ps_enabled)
{
    body_bringup_ps_enabled();
}

TEST_CASE(bringup_skips_tx_buff)
{
    body_bringup_skips_tx_buff();
}

TEST_CASE(bringup_aborts_at_failure)
{
    body_bringup_aborts_at_failure();
}

TEST_CASE(bringup_rejects_bad_args)
{
    body_bringup_rejects_bad_args();
}

/* The AMSDU builder is the fourth command the interface layer needs while it
 * publishes the rings; this pins its exact wire form. */
static void body_bringup_amsdu_builder(void)
{
    uint8_t buf[16];
    int n;

    mv_memset(buf, 0x5a, sizeof(buf));
    n = mv_cmd_amsdu_aggr_ctrl(buf, sizeof(buf), 0x1234, MV_ACT_GEN_SET, 1);
    CHECK_EQ(n, 14);
    CHECK_EQ(mv_get_le16(buf + 0), MV_CMD_AMSDU_AGGR_CTRL);
    CHECK_EQ(mv_get_le16(buf + 2), 14);
    CHECK_EQ(mv_get_le16(buf + 6), 0);           /* result */
    CHECK_EQ(mv_get_le16(buf + 8), MV_ACT_GEN_SET);
    CHECK_EQ(mv_get_le16(buf + 10), 1);          /* enable */
    CHECK_EQ(mv_get_le16(buf + 12), 0);          /* curr_buf_size */
    CHECK_EQ(buf[14], 0x5a);                     /* nothing past the command */
    CHECK_EQ(mv_cmd_amsdu_aggr_ctrl(buf, 13, 0, MV_ACT_GEN_SET, 1), MV_ENOSPC);
}

TEST_CASE(bringup_amsdu_builder)
{
    body_bringup_amsdu_builder();
}
