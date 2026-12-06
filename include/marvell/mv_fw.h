/*
 * MarvellAirPort - firmware image parsing.
 *
 * A firmware file is a chain of download records:
 *
 *   struct fw_dnld_header {          (16 bytes)
 *       le32 dnld_cmd;               CMD_1 / CMD_4 / CMD_5 / CMD_6 / CMD_7
 *       le32 base_addr;
 *       le32 data_length;
 *       le32 crc;
 *   };
 *   u8   data[data_length];
 *
 * That layout -- header immediately followed by payload, with no sequence
 * word -- was verified against the shipping 88W8897 image
 * (pcie8897_uapsta.bin, 723540 bytes), not taken from `struct
 * mwifiex_fw_data` in fw.h, which declares a `seq_num` field that the real
 * image does not contain at that position.
 *
 * The real image has two segments:
 *
 *   [CMD_1 x 503 @ base 0xA0000000]  ; 254592 payload bytes
 *   [CMD_6 len 0]                    ; segment separator
 *   [CMD_1 x 877 @ base 0x00000000]  ; 446836 payload bytes
 *   [CMD_4 len 0]                    ; end-of-download marker
 *
 * 1382 records (1380 payload records plus the two zero-length markers),
 * 701428 payload bytes, ending exactly at the file size.
 *
 * A Wi-Fi-only image begins with CMD_1: the whole file is streamed to the
 * card, so the Wi-Fi payload offset is 0.  Combo images begin with CMD_5/6/7
 * records describing other CPUs; mwifiex skips those and starts the Wi-Fi
 * firmware at the first byte after the CMD_6 record.
 *
 * The reference implementation validates record structure but never verifies
 * the crc field, and this module does the same -- the field is carried through
 * for diagnostics only.  Inventing a CRC gate the hardware does not apply
 * would change download behaviour.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_FW_H
#define MARVELL_MV_FW_H

#include "marvell/mv_types.h"

#define MV_FW_HDR_SIZE      16
#define MV_FW_BLOCK_HDR     MV_FW_HDR_SIZE

#define MV_FW_CMD_1         0x1   /* download payload                */
#define MV_FW_CMD_4         0x4   /* end of download                 */
#define MV_FW_CMD_5         0x5   /* start of a non-Wi-Fi section    */
#define MV_FW_CMD_6         0x6   /* separator / Wi-Fi payload begin */
#define MV_FW_CMD_7         0x7   /* continuation after CMD_5        */

/* The boot helper unlocks the transfer register in 256-byte units, and every
 * download transfer is rounded up to a whole number of them. */
#define MV_FW_DNLD_BLOCK    256

typedef struct mv_fw_block {
    uint32_t dnld_cmd;
    uint32_t base_addr;
    uint32_t data_length;
    uint32_t crc;             /* not validated, see above */
    const uint8_t *data;      /* data_length bytes (may be NULL when 0) */
} mv_fw_block_t;

typedef struct mv_fw_iter {
    const uint8_t *buf;
    size_t len;
    size_t off;
    uint32_t index;
} mv_fw_iter_t;

void mv_fw_iter_init(mv_fw_iter_t *it, const void *buf, size_t len);

/*
 * Fetches the next record.  Records with data_length 0 (CMD_4/5/6/7 markers)
 * are returned as blocks with data == NULL so the caller can see them.
 *   MV_OK      - block filled in
 *   MV_EAGAIN  - clean end of image
 *   MV_EBADMSG - truncated or malformed record, or a payload that extends
 *                past the end of the buffer
 */
mv_status_t mv_fw_iter_next(mv_fw_iter_t *it, mv_fw_block_t *blk);

/* True for a marker record (CMD_4/5/6/7 with no payload). */
int mv_fw_block_is_marker(const mv_fw_block_t *blk);

/* True for the CMD_4 record that ends a complete image. */
int mv_fw_block_is_end(const mv_fw_block_t *blk);

/*
 * Computes the byte offset at which the Wi-Fi firmware payload starts.
 * Returns MV_OK with *offset set (0 for a Wi-Fi-only image), or an error if
 * the image is not a valid firmware file.  Mirrors mwifiex_extract_wifi_fw()
 * but additionally rejects payloads that run past the buffer.
 */
mv_status_t mv_fw_wifi_offset(const void *image, size_t len, size_t *offset);

/* Number of 256-byte download transfers needed for len bytes. */
uint32_t mv_fw_transfer_count(size_t len);

#endif /* MARVELL_MV_FW_H */
