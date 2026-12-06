/*
 * MarvellAirPort - firmware image parsing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_fw.h"

void mv_fw_iter_init(mv_fw_iter_t *it, const void *buf, size_t len)
{
    it->buf = (const uint8_t *)buf;
    it->len = len;
    it->off = 0;
    it->index = 0;
}

mv_status_t mv_fw_iter_next(mv_fw_iter_t *it, mv_fw_block_t *blk)
{
    const uint8_t *p;
    uint32_t data_len;

    if (it->off == it->len)
        return MV_EAGAIN;

    if (it->off > it->len || it->len - it->off < MV_FW_BLOCK_HDR)
        return MV_EBADMSG;

    p = it->buf + it->off;
    blk->dnld_cmd = mv_get_le32(p);
    blk->base_addr = mv_get_le32(p + 4);
    data_len = mv_get_le32(p + 8);
    blk->data_length = data_len;
    blk->crc = mv_get_le32(p + 12);

    /* Reject a payload that does not fit; this also covers the 32-bit
     * wrap-around the reference code checks for separately. */
    if (data_len > it->len - it->off - MV_FW_BLOCK_HDR)
        return MV_EBADMSG;

    blk->data = data_len ? p + MV_FW_BLOCK_HDR : NULL;

    it->off += MV_FW_BLOCK_HDR + data_len;
    it->index++;
    return MV_OK;
}

int mv_fw_block_is_marker(const mv_fw_block_t *blk)
{
    if (blk->data_length != 0)
        return 0;

    switch (blk->dnld_cmd) {
    case MV_FW_CMD_4:
    case MV_FW_CMD_5:
    case MV_FW_CMD_6:
    case MV_FW_CMD_7:
        return 1;
    default:
        return 0;
    }
}

int mv_fw_block_is_end(const mv_fw_block_t *blk)
{
    return blk->dnld_cmd == MV_FW_CMD_4 && blk->data_length == 0;
}

mv_status_t mv_fw_wifi_offset(const void *image, size_t len, size_t *offset)
{
    mv_fw_iter_t it;
    mv_fw_block_t blk;
    int first_cmd = 0;
    int cmd7_before = 0;
    mv_status_t st;

    if (!image || !offset || len == 0)
        return MV_EINVAL;

    mv_fw_iter_init(&it, image, len);

    for (;;) {
        size_t block_end;

        st = mv_fw_iter_next(&it, &blk);
        if (st == MV_EAGAIN) {
            /* Ran off the end without finding the Wi-Fi payload. */
            return MV_EBADMSG;
        }
        if (st != MV_OK)
            return st;

        block_end = it.off;

        switch (blk.dnld_cmd) {
        case MV_FW_CMD_1:
            /* A Wi-Fi-only image starts with CMD_1: stream from byte 0. */
            if (!first_cmd) {
                *offset = 0;
                return MV_OK;
            }
            if (!cmd7_before)
                return MV_EBADMSG;
            break;
        case MV_FW_CMD_5:
            first_cmd = 1;
            break;
        case MV_FW_CMD_6:
            first_cmd = 1;
            /* Everything after this record is the Wi-Fi firmware. */
            if (block_end >= len)
                return MV_EBADMSG;
            *offset = block_end;
            return MV_OK;
        case MV_FW_CMD_7:
            first_cmd = 1;
            cmd7_before = 1;
            break;
        default:
            return MV_EBADMSG;
        }
    }
}

uint32_t mv_fw_transfer_count(size_t len)
{
    return (uint32_t)((len + MV_FW_DNLD_BLOCK - 1) / MV_FW_DNLD_BLOCK);
}
