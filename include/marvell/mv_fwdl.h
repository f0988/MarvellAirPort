/*
 * MarvellAirPort - firmware download state machine.
 *
 * After reset the boot helper owns the card: it reports, through the command
 * size register, how many bytes it will accept next.  The host answers by
 * publishing a DMA address and length and ringing the doorbell, then waits
 * for the helper to drop the doorbell bit.  A reported length with bit 0 set
 * is a CRC failure report: the same block must be sent again.
 *
 * Sequence transcribed from mwifiex_prog_fw_w_helper() (reference pcie.c
 * ~2160) and mwifiex_pcie_send_boot_cmd().
 *
 * Deliberate divergence: mwifiex sends whatever stale heap bytes follow the
 * payload up to the 256-byte transfer boundary.  We zero that padding, which
 * is both safer and invisible to the boot helper.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_FWDL_H
#define MARVELL_MV_FWDL_H

#include "marvell/mv_fw.h"
#include "marvell/mv_hw.h"
#include "marvell/mv_pcie.h"

typedef struct mv_fwdl_params {
    uint16_t block_size;    /* transfer granularity reported by the helper */
    uint16_t max_chunk;     /* largest single transfer we accept */
    uint16_t max_poll;      /* polls before deciding the helper is stuck */
    uint8_t max_crc_retry;  /* consecutive CRC failures tolerated */
} mv_fwdl_params_t;

typedef struct mv_fwdl_result {
    size_t payload_offset;  /* first byte of Wi-Fi firmware in the image */
    size_t bytes_sent;
    uint32_t transfers;
    uint32_t crc_retries;
} mv_fwdl_result_t;

void mv_fwdl_defaults(mv_fwdl_params_t *params);

/*
 * Downloads image[payload_offset..len) into the card's boot helper.
 * On MV_OK the card has acknowledged every block and reported zero length.
 */
mv_status_t mv_fw_download(const mv_hw_t *hw, const uint8_t *image, size_t len,
                           const mv_fwdl_params_t *params,
                           mv_fwdl_result_t *result);

/*
 * Post-download readiness handshake: masks host interrupts, writes the driver
 * ready cookie and polls the firmware status register for the same cookie.
 */
mv_status_t mv_fw_wait_ready(const mv_hw_t *hw, uint32_t poll_ms_per_try,
                             uint32_t max_tries);

#endif /* MARVELL_MV_FWDL_H */
