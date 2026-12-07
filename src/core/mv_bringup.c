/*
 * MarvellAirPort - firmware bring-up sequence (see mv_bringup.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_bringup.h"

/* Response scratch: the largest body here is GET_HW_SPEC (63 bytes plus the
 * optional TLV tail), so 256 bytes leaves room without a heap. */
#define MV_BRINGUP_RSP_MAX 256u

static mv_status_t submit(mv_dev_t *dev, uint8_t *frame, int built,
                          uint8_t *rsp, uint32_t cap, uint32_t *rsp_len)
{
    if (built < 0)
        return (mv_status_t)built;
    if ((size_t)built < MV_CMD_HDR_LEN)
        return MV_EBADMSG;

    return mv_dev_send(dev, mv_get_le16(frame),
                       frame + (size_t)MV_CMD_HDR_LEN,
                       (uint16_t)((size_t)built - MV_CMD_HDR_LEN),
                       rsp, cap, rsp_len);
}

mv_status_t mv_bringup(mv_dev_t *dev, const mv_bringup_cfg_t *cfg,
                       mv_bringup_result_t *out)
{
    uint8_t frame[MV_CMD_HW_SPEC_LEN];
    uint8_t rsp[MV_BRINGUP_RSP_MAX];
    uint32_t rsp_len = 0;
    uint32_t bits;
    mv_bringup_result_t res;
    mv_status_t st;
    int built;
    uint16_t seq = 0;   /* mv_dev_send assigns the real per-BSS sequence */

    if (dev == NULL || cfg == NULL)
        return MV_EINVAL;
    if (cfg->rings.txbd_count == 0 || cfg->rings.rxbd_count == 0 ||
        cfg->rings.evtbd_count == 0)
        return MV_EINVAL;
    if (cfg->rings.txbd_addr == 0 || cfg->rings.rxbd_addr == 0 ||
        cfg->rings.evtbd_addr == 0)
        return MV_EINVAL;

    mv_memset(&res, 0, sizeof(res));

    /* 1. Descriptor rings.  Must precede everything else on PCIe. */
    built = mv_cmd_pcie_desc_details(frame, sizeof(frame), seq, &cfg->rings);
    st = submit(dev, frame, built, rsp, sizeof(rsp), &rsp_len);
    if (st != MV_OK)
        goto out;
    res.steps_done++;

    /* 2. FUNC_INIT: 8-byte command, empty response. */
    built = mv_cmd_func_init(frame, sizeof(frame), seq);
    st = submit(dev, frame, built, rsp, sizeof(rsp), &rsp_len);
    if (st != MV_OK)
        goto out;
    res.steps_done++;

    /* 3. GET_HW_SPEC: the first response that carries state we keep. */
    built = mv_cmd_get_hw_spec(frame, sizeof(frame), seq);
    st = submit(dev, frame, built, rsp, sizeof(rsp), &rsp_len);
    if (st != MV_OK)
        goto out;
    {
        /* submit() returns the response frame starting at the command header,
         * so the body is the bytes after it. */
        if (rsp_len < MV_CMD_HDR_LEN) {
            st = MV_EBADMSG;
            goto out;
        }
        st = mv_rsp_get_hw_spec(rsp + MV_CMD_HDR_LEN,
                                (size_t)rsp_len - MV_CMD_HDR_LEN,
                                &res.hw_spec);
        if (st != MV_OK)
            goto out;
    }
    res.steps_done++;

    /* 4. RECONFIGURE_TX_BUFF. */
    if (cfg->tx_buf_size != 0) {
        built = mv_cmd_reconfigure_tx_buff(frame, sizeof(frame), seq,
                                           cfg->tx_buf_size);
        st = submit(dev, frame, built, rsp, sizeof(rsp), &rsp_len);
        if (st != MV_OK)
            goto out;
        res.tx_buf_size = cfg->tx_buf_size;
        res.steps_done++;
    }

    /* 5. PS_MODE_ENH.  Linux enables station power save by default
     * (sta_cmd.c:2435-2444: EN_AUTO_PS | BITMAP_STA_PS), but the
     * sleep-confirm path is not implemented here, so this driver
     * deliberately disables it.  DIS_AUTO_PS is not a no-op: it overrides
     * the firmware default. */
    res.ps_action = cfg->enable_sta_ps ? MV_PS_ACTION_EN_AUTO_PS
                                       : MV_PS_ACTION_DIS_AUTO_PS;
    built = mv_cmd_ps_mode_enh(frame, sizeof(frame), seq, res.ps_action,
                               MV_PS_BITMAP_STA_PS);
    st = submit(dev, frame, built, rsp, sizeof(rsp), &rsp_len);
    if (st != MV_OK)
        goto out;
    res.steps_done++;

    /* 6. MAC_CONTROL last: RX and TX on, Ethernet-II framing, dynamic
     * bandwidth.  ETHERNETII_ENABLE is not optional here: the rings carry
     * Ethernet frames (mv_data.h writes MV_TYPE_DATA with an Ethernet payload),
     * and without it the firmware keeps 802.11 framing.  The reference's
     * station filter is exactly these four bits (init.c:94-96) and this command
     * re-sends `curr_pkt_filter` (sta_cmd.c:2485-2487). */
    bits = MV_ACT_MAC_RX_ON | MV_ACT_MAC_TX_ON |
           MV_ACT_MAC_ETHERNETII_ENABLE | MV_ACT_MAC_DYNAMIC_BW_ENABLE;
    built = mv_cmd_mac_control(frame, sizeof(frame), seq, bits);
    st = submit(dev, frame, built, rsp, sizeof(rsp), &rsp_len);
    if (st != MV_OK)
        goto out;
    res.steps_done++;

out:
    if (out != NULL)
        *out = res;
    return st;
}

const char *mv_bringup_step_name(mv_bringup_step_t step)
{
    switch (step) {
    case MV_BRINGUP_STEP_DESC_DETAILS: return "pcie-desc-details";
    case MV_BRINGUP_STEP_FUNC_INIT:    return "func-init";
    case MV_BRINGUP_STEP_HW_SPEC:      return "get-hw-spec";
    case MV_BRINGUP_STEP_TX_BUFF:      return "reconfigure-tx-buff";
    case MV_BRINGUP_STEP_PS_MODE:      return "ps-mode-enh";
    case MV_BRINGUP_STEP_MAC_CONTROL:  return "mac-control";
    default:                           return "unknown";
    }
}
