/*
 * MarvellAirPort - firmware download state machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_fwdl.h"

void mv_fwdl_defaults(mv_fwdl_params_t *params)
{
    params->block_size = MV_FW_DNLD_BLOCK;
    params->max_chunk = MV_MAX_UPLD_SIZE;
    params->max_poll = MV_MAX_POLL_TRIES;
    params->max_crc_retry = MV_MAX_WRITE_IOMEM_RETRY;
}

mv_status_t mv_fw_check_state(const mv_hw_t *hw, uint32_t *fw_status,
                              int *ready)
{
    mv_status_t st;
    uint32_t status = 0;

    if (!hw || !hw->ops || !fw_status || !ready)
        return MV_EINVAL;

    /*
     * Same register writes as mwifiex_check_fw_status(): mask the host
     * interrupt sources and publish the driver-ready cookie, then sample the
     * firmware status once.  Linux treats a card that already answers with the
     * cookie as running and skips the download entirely.
     */
    st = mv_hw_write32(hw, MV_REG_HOST_INT_STATUS_MASK, MV_HOST_INTR_MASK);
    if (st != MV_OK)
        return st;
    st = mv_hw_write32(hw, MV_REG_DRV_RDY, MV_FW_READY_COOKIE);
    if (st != MV_OK)
        return st;
    st = mv_hw_read32(hw, MV_REG_FW_STATUS, &status);
    if (st != MV_OK)
        return st;

    *fw_status = status;
    *ready = (status == MV_FW_READY_COOKIE);
    return MV_OK;
}

mv_status_t mv_fw_download(const mv_hw_t *hw, const uint8_t *image, size_t len,
                           const mv_fwdl_params_t *params,
                           mv_fwdl_result_t *result)
{
    mv_fwdl_params_t def;
    mv_fwdl_result_t local;
    mv_status_t st;
    uint8_t *buf = NULL;
    uint64_t paddr = 0;
    size_t off;
    size_t buf_size;
    uint32_t tx_blocks = 0;
    uint32_t crc_run = 0;

    if (!hw || !hw->ops || !image || len == 0)
        return MV_EINVAL;

    if (!params) {
        mv_fwdl_defaults(&def);
        params = &def;
    }
    if (params->block_size == 0 || params->max_chunk == 0 ||
        params->max_poll == 0)
        return MV_EINVAL;

    mv_memset(&local, 0, sizeof(local));

    st = mv_fw_wifi_offset(image, len, &local.payload_offset);
    if (st != MV_OK)
        return st;
    if (local.payload_offset >= len)
        return MV_EBADMSG;

    off = local.payload_offset;

    /* Stop the firmware from raising interrupts while the helper runs. */
    st = mv_hw_write32(hw, MV_REG_HOST_INT_MASK, 0);
    if (st != MV_OK)
        return st;

    buf_size = (size_t)params->max_chunk + params->block_size;
    st = mv_hw_dma_alloc(hw, buf_size, (void **)&buf, &paddr);
    if (st != MV_OK)
        return st;

    for (;;) {
        uint32_t reported = 0;
        uint32_t txlen;
        uint32_t tries;
        uint32_t dma_len;

        if (off >= len)
            break;

        /* Wait for the helper to ask for more data.  Zero means done. */
        for (tries = 0; tries < params->max_poll; tries++) {
            st = mv_hw_read32(hw, MV_REG_CMD_SIZE, &reported);
            if (st != MV_OK)
                goto out;
            if (reported != 0)
                break;
            mv_hw_delay_us(hw, 10);
        }
        if (reported == 0)
            break;

        if (reported > params->max_chunk) {
            st = MV_EBADMSG;
            goto out;
        }

        txlen = reported;
        if (reported & 1u) {
            /* CRC failure reported by the helper: resend the same block. */
            if (++crc_run > params->max_crc_retry) {
                st = MV_EIO;
                goto out;
            }
            local.crc_retries++;
            if (tx_blocks == 0) {
                st = MV_EBADMSG;
                goto out;
            }
            txlen = 0;
        } else {
            crc_run = 0;
            if (txlen > len - off)
                txlen = (uint32_t)(len - off);
            tx_blocks = (txlen + params->block_size - 1) / params->block_size;
            mv_memcpy(buf, image + off, txlen);
            /* Zero the padding up to the transfer boundary. */
            mv_memset(buf + txlen, 0,
                      (size_t)tx_blocks * params->block_size - txlen);
        }

        dma_len = tx_blocks * params->block_size;

        st = mv_hw_write32(hw, MV_REG_CMD_ADDR_LO, (uint32_t)paddr);
        if (st != MV_OK)
            goto out;
        st = mv_hw_write32(hw, MV_REG_CMD_ADDR_HI, (uint32_t)(paddr >> 32));
        if (st != MV_OK)
            goto out;
        st = mv_hw_write32(hw, MV_REG_CMD_SIZE, dma_len);
        if (st != MV_OK)
            goto out;
        st = mv_hw_write32(hw, MV_REG_CPU_INT_EVENT, MV_CPU_INTR_DOOR_BELL);
        if (st != MV_OK)
            goto out;

        /* Wait for the helper to acknowledge by clearing the doorbell bit. */
        for (tries = 0; tries < params->max_poll; tries++) {
            uint32_t intr = 0;

            st = mv_hw_read32(hw, MV_REG_CPU_INT_STATUS, &intr);
            if (st != MV_OK)
                goto out;
            if (!(intr & MV_CPU_INTR_DOOR_BELL))
                break;
            mv_hw_delay_us(hw, 10);
        }
        if (tries == params->max_poll) {
            st = MV_ETIMEDOUT;
            goto out;
        }

        local.transfers++;
        if (txlen != 0) {
            off += txlen;
            local.bytes_sent += txlen;
        }
    }

    st = MV_OK;

out:
    if (buf)
        mv_hw_dma_free(hw, buf_size, buf, paddr);
    if (st == MV_OK && result)
        *result = local;
    return st;
}

mv_status_t mv_fw_wait_ready(const mv_hw_t *hw, uint32_t poll_ms_per_try,
                             uint32_t max_tries)
{
    mv_status_t st;
    uint32_t tries;

    if (!hw || !hw->ops)
        return MV_EINVAL;
    if (max_tries == 0)
        max_tries = MV_FW_STATUS_POLL_COUNT;

    st = mv_hw_write32(hw, MV_REG_HOST_INT_STATUS_MASK, MV_HOST_INTR_MASK);
    if (st != MV_OK)
        return st;

    st = mv_hw_write32(hw, MV_REG_DRV_RDY, MV_FW_READY_COOKIE);
    if (st != MV_OK)
        return st;

    for (tries = 0; tries < max_tries; tries++) {
        uint32_t status = 0;

        st = mv_hw_read32(hw, MV_REG_FW_STATUS, &status);
        if (st != MV_OK)
            return st;
        if (status == MV_FW_READY_COOKIE)
            return MV_OK;
        mv_hw_delay_ms(hw, poll_ms_per_try ? poll_ms_per_try
                                           : MV_FW_STATUS_POLL_MS);
    }

    return MV_ETIMEDOUT;
}

mv_status_t mv_fw_enable_host_int(const mv_hw_t *hw)
{
    if (!hw || !hw->ops)
        return MV_EINVAL;

    /* mwifiex_pcie_enable_host_int(): 0xC34 <- HOST_INTR_MASK. */
    return mv_hw_write32(hw, MV_REG_HOST_INT_MASK, MV_HOST_INTR_MASK);
}
