/*
 * MarvellAirPort - MLAN host command transport.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_dev.h"

#define MV_DEV_DEFAULT_POLL_US  20u

static mv_status_t mv_dev_check(const mv_dev_t *dev)
{
    if (dev == NULL || dev->hw == NULL || dev->cmd_buf == NULL ||
        dev->rsp_buf == NULL)
        return MV_EINVAL;
    return MV_OK;
}

mv_status_t mv_dev_init(mv_dev_t *dev, const mv_hw_t *hw,
                        void *cmd_buf, uint64_t cmd_paddr, uint32_t cmd_cap,
                        void *rsp_buf, uint64_t rsp_paddr, uint32_t rsp_cap)
{
    if (dev == NULL || hw == NULL || cmd_buf == NULL || rsp_buf == NULL)
        return MV_EINVAL;
    /* Both buffers must hold at least one maximal command plus its headers. */
    if (cmd_cap < MV_INTF_HDR_LEN + MV_CMD_HDR_LEN ||
        rsp_cap < MV_INTF_HDR_LEN + MV_CMD_HDR_LEN)
        return MV_EINVAL;

    mv_memset(dev, 0, sizeof(*dev));
    dev->hw = hw;
    dev->cmd_buf = (uint8_t *)cmd_buf;
    dev->cmd_paddr = cmd_paddr;
    dev->cmd_cap = cmd_cap;
    dev->rsp_buf = (uint8_t *)rsp_buf;
    dev->rsp_paddr = rsp_paddr;
    dev->rsp_cap = rsp_cap;
    dev->bss_type = 0;
    dev->bss_num = 0;
    dev->timeout_ms = MV_CMD_TIMEOUT_MS;
    dev->poll_us = MV_DEV_DEFAULT_POLL_US;
    return MV_OK;
}

void mv_dev_set_bss(mv_dev_t *dev, uint8_t bss_type, uint8_t bss_num)
{
    if (dev == NULL)
        return;
    if (bss_type >= MV_DEV_BSS_TYPE_COUNT || bss_num >= MV_DEV_BSS_NUM_COUNT)
        return;
    dev->bss_type = bss_type;
    dev->bss_num = bss_num;
}

uint8_t mv_dev_next_seq(mv_dev_t *dev)
{
    uint8_t seq;

    if (dev == NULL || dev->bss_type >= MV_DEV_BSS_TYPE_COUNT ||
        dev->bss_num >= MV_DEV_BSS_NUM_COUNT)
        return 0;

    seq = dev->seq[dev->bss_type][dev->bss_num];
    dev->seq[dev->bss_type][dev->bss_num] = (uint8_t)(seq + 1u);
    return seq;
}

mv_status_t mv_dev_wait_int(mv_dev_t *dev, uint32_t bit, uint32_t timeout_ms,
                            uint32_t *status_out)
{
    uint32_t elapsed_us = 0;
    uint32_t limit_us;
    uint32_t status = 0;

    if (status_out != NULL)
        *status_out = 0;
    if (dev == NULL || dev->hw == NULL)
        return MV_EINVAL;

    limit_us = timeout_ms * 1000u;
    for (;;) {
        mv_status_t st = mv_hw_read32(dev->hw, MV_REG_HOST_INT_STATUS, &status);

        if (st != MV_OK) {
            dev->stats.reg_errors++;
            return st;
        }
        if ((status & bit) != 0) {
            if (status_out != NULL)
                *status_out = status;
            return MV_OK;
        }
        if (elapsed_us >= limit_us) {
            if (status_out != NULL)
                *status_out = status;
            return MV_ETIMEDOUT;
        }
        mv_hw_delay_us(dev->hw, dev->poll_us);
        elapsed_us += dev->poll_us;
    }
}

mv_status_t mv_dev_ack_int(mv_dev_t *dev, uint32_t status)
{
    if (dev == NULL || dev->hw == NULL)
        return MV_EINVAL;
    /*
     * The reference driver acknowledges by writing the inverse mask
     * (pcie.c:2428). That only works if the status register clears the bits
     * that are written as zero, so the pending bits receive 0 and every
     * other bit is left alone.
     */
    return mv_hw_write32(dev->hw, MV_REG_HOST_INT_STATUS, ~status);
}

mv_status_t mv_dev_release_rsp(mv_dev_t *dev)
{
    mv_status_t st;

    if (dev == NULL || dev->hw == NULL)
        return MV_EINVAL;

    st = mv_hw_write32(dev->hw, MV_REG_CMDRSP_ADDR_LO, 0);
    if (st != MV_OK)
        return st;
    return mv_hw_write32(dev->hw, MV_REG_CMDRSP_ADDR_HI, 0);
}

static mv_status_t mv_dev_arm(mv_dev_t *dev, uint32_t total_len)
{
    mv_status_t st;

    st = mv_hw_write32(dev->hw, MV_REG_CMDRSP_ADDR_LO,
                       (uint32_t)dev->rsp_paddr);
    if (st != MV_OK)
        return st;
    st = mv_hw_write32(dev->hw, MV_REG_CMDRSP_ADDR_HI,
                       (uint32_t)(dev->rsp_paddr >> 32));
    if (st != MV_OK)
        return st;
    st = mv_hw_write32(dev->hw, MV_REG_CMD_ADDR_LO, (uint32_t)dev->cmd_paddr);
    if (st != MV_OK)
        return st;
    st = mv_hw_write32(dev->hw, MV_REG_CMD_ADDR_HI,
                       (uint32_t)(dev->cmd_paddr >> 32));
    if (st != MV_OK)
        return st;
    st = mv_hw_write32(dev->hw, MV_REG_CMD_SIZE, total_len);
    if (st != MV_OK)
        return st;
    /* CPU_INTR_DOOR_BELL, pcie.h:74. */
    return mv_hw_write32(dev->hw, MV_REG_CPU_INT_EVENT, 0x02u);
}

mv_status_t mv_dev_send(mv_dev_t *dev, uint16_t cmd,
                        const void *body, uint16_t body_len,
                        void *rsp, uint32_t rsp_cap, uint32_t *rsp_len)
{
    mv_status_t st;
    uint32_t total;
    uint32_t rx_len = 0;
    uint32_t status = 0;
    uint8_t seq;
    mv_cmd_hdr_t hdr;

    if (rsp_len != NULL)
        *rsp_len = 0;
    if (rsp == NULL)
        return MV_EINVAL;
    st = mv_dev_check(dev);
    if (st != MV_OK)
        return st;
    if (body == NULL && body_len != 0)
        return MV_EINVAL;

    total = (uint32_t)MV_INTF_HDR_LEN + MV_CMD_HDR_LEN + body_len;
    if (total > dev->cmd_cap || total > (uint32_t)MV_MLAN_MAX_CMD)
        return MV_ENOSPC;

    /* Lay out the frame exactly as the firmware expects it. */
    mv_memset(dev->cmd_buf, 0, total);
    mv_intf_hdr_write(dev->cmd_buf, (uint16_t)total, MV_TYPE_CMD);
    seq = mv_dev_next_seq(dev);
    mv_cmd_hdr_write(dev->cmd_buf + MV_INTF_HDR_LEN, cmd,
                     (uint16_t)(MV_CMD_HDR_LEN + body_len),
                     mv_cmd_seq_encode(seq, dev->bss_num, dev->bss_type));
    if (body_len != 0)
        mv_memcpy(dev->cmd_buf + MV_INTF_HDR_LEN + MV_CMD_HDR_LEN, body,
                  body_len);

    /*
     * Clear any stale interrupt state first: a late acknowledgement from a
     * previous command must not be mistaken for this one's response.
     */
    st = mv_hw_read32(dev->hw, MV_REG_HOST_INT_STATUS, &status);
    if (st != MV_OK)
        return st;
    if ((status & MV_HOST_INTR_CMD_DONE) != 0) {
        /* Leave RX/TX/event bits to the interrupt handler; only a stale
         * command completion would be mistaken for this command's. */
        st = mv_dev_ack_int(dev, MV_HOST_INTR_CMD_DONE);
        if (st != MV_OK)
            return st;
    }

    st = mv_dev_arm(dev, total);
    if (st != MV_OK)
        return st;

    dev->stats.cmds_sent++;

    st = mv_dev_wait_int(dev, MV_HOST_INTR_CMD_DONE, dev->timeout_ms, &status);
    if (st == MV_ETIMEDOUT) {
        dev->stats.cmd_timeouts++;
        /* A late completion would otherwise keep the level-triggered line
         * asserted with no command left to consume it. */
        mv_dev_ack_int(dev, MV_HOST_INTR_CMD_DONE);
        return MV_ETIMEDOUT;
    }
    if (st != MV_OK)
        return st;

    /*
     * The response length lives in the interface header the firmware wrote
     * into the response buffer, not in CMD_SIZE: that register still holds
     * the length the host wrote for this command.  Linux reads the same
     * le16 from skb->data (mwifiex_pcie_process_cmd_complete()).
     */
    rx_len = mv_intf_hdr_len(dev->rsp_buf);

    if (rx_len < (uint32_t)MV_INTF_HDR_LEN + MV_CMD_HDR_LEN ||
        rx_len > dev->rsp_cap) {
        dev->stats.bad_responses++;
        mv_dev_ack_int(dev, MV_HOST_INTR_CMD_DONE);
        mv_dev_release_rsp(dev);
        return MV_EBADMSG;
    }

    st = mv_dev_ack_int(dev, MV_HOST_INTR_CMD_DONE);
    if (st != MV_OK)
        return st;

    mv_cmd_hdr_read(dev->rsp_buf + MV_INTF_HDR_LEN, &hdr);
    if (hdr.size < (uint16_t)MV_CMD_HDR_LEN ||
        (uint32_t)hdr.size + (uint32_t)MV_INTF_HDR_LEN > rx_len) {
        dev->stats.bad_responses++;
        mv_dev_release_rsp(dev);
        return MV_EBADMSG;
    }

    /*
     * Hand the payload to the caller before clearing the address registers:
     * the response lives in the same buffer the firmware would use next.
     */
    {
        uint16_t payload = mv_intf_hdr_payload_len(dev->rsp_buf);
        uint16_t result = 0;
        mv_status_t vst;

        if (payload > (uint16_t)(rx_len - MV_INTF_HDR_LEN))
            payload = (uint16_t)(rx_len - MV_INTF_HDR_LEN);
        if (payload < (uint16_t)MV_CMD_HDR_LEN)
            payload = (uint16_t)MV_CMD_HDR_LEN;
        if ((uint32_t)payload > rsp_cap)
            payload = (uint16_t)rsp_cap;

        vst = mv_cmd_response_check(dev->rsp_buf + MV_INTF_HDR_LEN, payload,
                                    cmd, &result);
        if (vst == MV_OK) {
            if (rsp_len != NULL)
                *rsp_len = payload;
            mv_memcpy(rsp, dev->rsp_buf + MV_INTF_HDR_LEN, payload);
        } else if (vst == MV_EIO) {
            dev->stats.fw_errors++;
        } else {
            dev->stats.bad_responses++;
        }

        mv_dev_release_rsp(dev);
        return vst;
    }
}
