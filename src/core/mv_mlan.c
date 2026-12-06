/*
 * MarvellAirPort - MLAN host command framing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_mlan.h"

void mv_intf_hdr_write(uint8_t *buf, uint16_t total_len, uint16_t type)
{
    mv_put_le16(buf, total_len);
    mv_put_le16(buf + 2, type);
}

uint16_t mv_intf_hdr_len(const uint8_t *buf)
{
    return mv_get_le16(buf);
}

uint16_t mv_intf_hdr_payload_len(const uint8_t *buf)
{
    uint16_t total = mv_get_le16(buf);

    return total > MV_INTF_HDR_LEN ? (uint16_t)(total - MV_INTF_HDR_LEN) : 0u;
}

uint16_t mv_intf_hdr_type(const uint8_t *buf)
{
    return mv_get_le16(buf + 2);
}

void mv_cmd_hdr_write(uint8_t *buf, uint16_t command, uint16_t size,
                      uint16_t seq_num)
{
    mv_put_le16(buf, command);
    mv_put_le16(buf + 2, size);
    mv_put_le16(buf + 4, seq_num);
    mv_put_le16(buf + 6, MV_CMD_RESULT_OK);
}

void mv_cmd_hdr_read(const uint8_t *buf, mv_cmd_hdr_t *out)
{
    out->command = mv_get_le16(buf);
    out->size = mv_get_le16(buf + 2);
    out->seq_num = mv_get_le16(buf + 4);
    out->result = mv_get_le16(buf + 6);
}

uint16_t mv_cmd_seq_encode(uint8_t seq, uint8_t bss_num, uint8_t bss_type)
{
    return (uint16_t)((seq & 0x00ff) | ((bss_num & 0x000f) << 8) |
                      ((bss_type & 0x000f) << 12));
}

void mv_cmd_seq_decode(uint16_t seq_num, uint8_t *seq, uint8_t *bss_num,
                       uint8_t *bss_type)
{
    if (seq)
        *seq = (uint8_t)(seq_num & 0x00ff);
    if (bss_num)
        *bss_num = (uint8_t)((seq_num & 0x0f00) >> 8);
    if (bss_type)
        *bss_type = (uint8_t)((seq_num & 0xf000) >> 12);
}

mv_status_t mv_cmd_response_check(const void *resp, size_t len,
                                  uint16_t expected_cmd, uint16_t *result_out)
{
    mv_cmd_hdr_t hdr;

    if (!resp || len < MV_CMD_HDR_LEN)
        return MV_EBADMSG;

    mv_cmd_hdr_read((const uint8_t *)resp, &hdr);

    /* The firmware mirrors the command with RET_BIT set; the low bits must
     * still match the command we sent. */
    if ((hdr.command & MV_CMD_RET_BIT) == 0)
        return MV_EBADMSG;
    if ((hdr.command & MV_CMD_ID_MASK) != (expected_cmd & MV_CMD_ID_MASK))
        return MV_EBADMSG;
    if (hdr.size < MV_CMD_HDR_LEN || hdr.size > len)
        return MV_EBADMSG;

    if (result_out)
        *result_out = hdr.result;

    return hdr.result == MV_CMD_RESULT_OK ? MV_OK : MV_EIO;
}
