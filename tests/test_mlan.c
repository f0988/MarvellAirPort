/*
 * MarvellAirPort - MLAN framing tests.
 *
 * Byte-level expectations come from mwifiex: seq packing is
 * HostCmd_SET_SEQ_NO_BSS_INFO (fw.h:519) and responses set RET_BIT.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_mlan.h"
#include "marvell/mv_types.h"

TEST_CASE(mlan_intf_hdr)
{
    uint8_t buf[8];

    mv_intf_hdr_write(buf, 0x0020, MV_TYPE_CMD);
    CHECK_EQ(buf[0], 0x20);
    CHECK_EQ(buf[1], 0x00);
    CHECK_EQ(buf[2], 0x01);
    CHECK_EQ(buf[3], 0x00);
    CHECK_EQ(mv_intf_hdr_len(buf), 0x20);
    CHECK_EQ(mv_intf_hdr_type(buf), MV_TYPE_CMD);

    /* Event and data tags. */
    mv_intf_hdr_write(buf, 0x1234, MV_TYPE_EVENT);
    CHECK_EQ(mv_intf_hdr_len(buf), 0x1234);
    CHECK_EQ(mv_intf_hdr_type(buf), MV_TYPE_EVENT);

    mv_intf_hdr_write(buf, 60, MV_TYPE_DATA);
    CHECK_EQ(mv_intf_hdr_type(buf), MV_TYPE_DATA);
    CHECK_EQ(buf[2], 0x00);

    /*
     * The length field counts the header itself, so the payload length is
     * total - 4 and degenerate totals must not underflow.
     */
    mv_intf_hdr_write(buf, MV_INTF_HDR_LEN + 60, MV_TYPE_DATA);
    CHECK_EQ(mv_intf_hdr_payload_len(buf), 60);
    mv_intf_hdr_write(buf, MV_INTF_HDR_LEN, MV_TYPE_CMD);
    CHECK_EQ(mv_intf_hdr_payload_len(buf), 0);
    mv_intf_hdr_write(buf, 2, MV_TYPE_CMD);
    CHECK_EQ(mv_intf_hdr_payload_len(buf), 0);
}

TEST_CASE(mlan_cmd_hdr)
{
    uint8_t buf[MV_CMD_HDR_LEN];
    mv_cmd_hdr_t hdr;
    uint16_t seq = mv_cmd_seq_encode(7, 0, 0);

    mv_cmd_hdr_write(buf, MV_CMD_802_11_SCAN, 0x0040, seq);

    CHECK_EQ(buf[0], 0x06);
    CHECK_EQ(buf[1], 0x00);
    CHECK_EQ(buf[2], 0x40);
    CHECK_EQ(buf[3], 0x00);
    CHECK_EQ(buf[4], 0x07);
    CHECK_EQ(buf[5], 0x00);
    CHECK_EQ(buf[6], 0x00);
    CHECK_EQ(buf[7], 0x00);

    mv_cmd_hdr_read(buf, &hdr);
    CHECK_EQ(hdr.command, MV_CMD_802_11_SCAN);
    CHECK_EQ(hdr.size, 0x40);
    CHECK_EQ(hdr.seq_num, seq);
    CHECK_EQ(hdr.result, MV_CMD_RESULT_OK);
}

TEST_CASE(mlan_seq_pack)
{
    uint8_t seq, num, type;

    /* seq in bits 0-7, bss number 8-11, bss type 12-15. */
    CHECK_EQ(mv_cmd_seq_encode(1, 0, 0), 0x0001);
    CHECK_EQ(mv_cmd_seq_encode(0xff, 0, 0), 0x00ff);
    CHECK_EQ(mv_cmd_seq_encode(2, 3, 2), 0x2302);
    CHECK_EQ(mv_cmd_seq_encode(0, 0, 1), 0x1000);
    /* All fields use their full width without spilling into neighbours. */
    CHECK_EQ(mv_cmd_seq_encode(0xff, 0x0f, 0x0f), 0xffff);
    CHECK_EQ(mv_cmd_seq_encode(0x00, 0x0f, 0x00), 0x0f00);

    mv_cmd_seq_decode(0x2302, &seq, &num, &type);
    CHECK_EQ(seq, 2);
    CHECK_EQ(num, 3);
    CHECK_EQ(type, 2);

    /* NULL out-parameters are allowed. */
    mv_cmd_seq_decode(0x2302, NULL, NULL, NULL);
}

TEST_CASE(mlan_response_check)
{
    uint8_t buf[MV_CMD_HDR_LEN + 4];
    uint16_t result = 0xffff;

    memset(buf, 0, sizeof(buf));

    /* Well-formed success response. */
    mv_cmd_hdr_write(buf, MV_CMD_802_11_SCAN | MV_CMD_RET_BIT, 12,
                     mv_cmd_seq_encode(1, 0, 0));
    CHECK_EQ(mv_cmd_response_check(buf, sizeof(buf), MV_CMD_802_11_SCAN,
                                   &result), MV_OK);
    CHECK_EQ(result, 0);

    /* Firmware error result is surfaced. */
    mv_put_le16(buf + 6, 0x0009);
    CHECK_EQ(mv_cmd_response_check(buf, sizeof(buf), MV_CMD_802_11_SCAN,
                                   &result), MV_EIO);
    CHECK_EQ(result, 9);

    /* Missing RET_BIT. */
    mv_cmd_hdr_write(buf, MV_CMD_802_11_SCAN, 12, 1);
    CHECK_EQ(mv_cmd_response_check(buf, sizeof(buf), MV_CMD_802_11_SCAN,
                                   NULL), MV_EBADMSG);

    /* Response for a different command. */
    mv_cmd_hdr_write(buf, MV_CMD_802_11_ASSOCIATE | MV_CMD_RET_BIT, 12, 1);
    CHECK_EQ(mv_cmd_response_check(buf, sizeof(buf), MV_CMD_802_11_SCAN,
                                   NULL), MV_EBADMSG);

    /* Truncated buffer, and a size field larger than the buffer. */
    CHECK_EQ(mv_cmd_response_check(buf, 7, MV_CMD_802_11_SCAN, NULL),
             MV_EBADMSG);
    mv_cmd_hdr_write(buf, MV_CMD_802_11_SCAN | MV_CMD_RET_BIT, 64, 1);
    CHECK_EQ(mv_cmd_response_check(buf, 12, MV_CMD_802_11_SCAN, NULL),
             MV_EBADMSG);

    /* Size smaller than the header itself. */
    mv_cmd_hdr_write(buf, MV_CMD_802_11_SCAN | MV_CMD_RET_BIT, 4, 1);
    CHECK_EQ(mv_cmd_response_check(buf, sizeof(buf), MV_CMD_802_11_SCAN,
                                   NULL), MV_EBADMSG);
}
