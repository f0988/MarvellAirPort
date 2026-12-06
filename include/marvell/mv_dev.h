/*
 * MarvellAirPort - MLAN host command transport (command/response transaction).
 *
 * The 8897 does not have a command ring: a host command is placed in a DMA
 * buffer whose address is published in the "command address" scratch
 * registers, the length goes into the length register, and the doorbell is
 * rung. The firmware DMAs the command, processes it, and writes the response
 * into a *second* pre-registered buffer (the CMDRSP buffer) before raising
 * the command-done interrupt. One command is outstanding at a time.
 *
 * Sequence transcribed from mwifiex pcie.c:1715 (`mwifiex_pcie_send_cmd`)
 * and pcie.c:1815 (`mwifiex_pcie_process_cmd_resp`):
 *
 *   1. interface header: total length (header included) + type = CMD
 *   2. write CMDRSP buffer address to 0xCD0/0xCD4
 *   3. write command buffer address to 0xC10/0xC14
 *   4. write total length to 0xC40
 *   5. write doorbell 0x02 to 0xC18
 *   6. wait for host interrupt bit 0x04, then read the response length from
 *      0xC40 and the frame from the CMDRSP buffer
 *   7. acknowledge by writing ~status to 0xC30, and zero the CMDRSP address
 *      registers so the firmware cannot write into the buffer again
 *
 * The 8897 register table (pcie.c:61-75) maps cmd_addr_lo/hi to SCRATCH_0/1
 * (0xC10/0xC14) and cmdrsp_addr_lo/hi to SCRATCH_4/5 (0xCD0/0xCD4). They are
 * distinct registers; do not conflate them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_DEV_H
#define MARVELL_MV_DEV_H

#include "marvell/mv_mlan.h"
#include "marvell/mv_hw.h"
#include "marvell/mv_pcie.h"

#define MV_DEV_BSS_TYPE_COUNT  4u
#define MV_DEV_BSS_NUM_COUNT   4u


typedef struct mv_dev_stats {
    uint32_t cmds_sent;
    uint32_t cmd_timeouts;
    uint32_t bad_responses;
    uint32_t fw_errors;
    uint32_t reg_errors;
} mv_dev_stats_t;

/*
 * One device instance. The two DMA buffers are owned by the caller (the kext
 * allocates them with IODMACommand; the tests place them in host memory).
 */
typedef struct mv_dev {
    const mv_hw_t *hw;

    uint8_t *cmd_buf;
    uint64_t cmd_paddr;
    uint32_t cmd_cap;

    uint8_t *rsp_buf;
    uint64_t rsp_paddr;
    uint32_t rsp_cap;

    uint8_t seq[MV_DEV_BSS_TYPE_COUNT][MV_DEV_BSS_NUM_COUNT];
    uint8_t bss_type;
    uint8_t bss_num;

    uint32_t timeout_ms;   /* default MV_CMD_TIMEOUT_MS */
    uint32_t poll_us;      /* poll interval while waiting for the interrupt */

    mv_dev_stats_t stats;
} mv_dev_t;

mv_status_t mv_dev_init(mv_dev_t *dev, const mv_hw_t *hw,
                        void *cmd_buf, uint64_t cmd_paddr, uint32_t cmd_cap,
                        void *rsp_buf, uint64_t rsp_paddr, uint32_t rsp_cap);

/* Select the BSS whose sequence counter subsequent commands use. */
void mv_dev_set_bss(mv_dev_t *dev, uint8_t bss_type, uint8_t bss_num);

/* Next sequence number for the current BSS (wraps at 256). */
uint8_t mv_dev_next_seq(mv_dev_t *dev);

/*
 * Sends one command and copies the *response frame* into rsp: it starts at
 * the firmware command header (host_cmd_ds_command), the PCIe interface
 * header is removed. That is the form mv_cmd_response_check() and the
 * command response parsers expect. The body must already be in the wire format produced by
 * mv_cmd_* builders: it starts with the action word where the command has
 * one, and its length must not exceed MV_MLAN_MAX_CMD - 12.
 *
 * Returns MV_OK on a well formed response with result 0, MV_ETIMEDOUT if the
 * firmware never answered, MV_EBADMSG for a malformed/mismatched response,
 * MV_EIO when the firmware reported an error result, MV_ENOSPC when the
 * response does not fit in rsp_cap.
 * *rsp_len (may be NULL) receives the payload length in every case where the
 * response was readable.
 */
mv_status_t mv_dev_send(mv_dev_t *dev, uint16_t cmd,
                        const void *body, uint16_t body_len,
                        void *rsp, uint32_t rsp_cap, uint32_t *rsp_len);

/*
 * Polls HOST_INT_STATUS until `bit` is set or the timeout elapses. Returns the
 * status word that was observed in *status_out (0 when nothing was seen).
 * Does not acknowledge anything.
 */
mv_status_t mv_dev_wait_int(mv_dev_t *dev, uint32_t bit, uint32_t timeout_ms,
                            uint32_t *status_out);

/* Writes ~status to the status register, as the reference driver does. */
mv_status_t mv_dev_ack_int(mv_dev_t *dev, uint32_t status);

/* Clears the CMDRSP address registers after a response was consumed. */
mv_status_t mv_dev_release_rsp(mv_dev_t *dev);

#endif /* MARVELL_MV_DEV_H */
