/*
 * MarvellAirPort - little/big endian accessor tests.
 *
 * Firmware structures are little-endian regardless of host, and several are
 * only byte-aligned, so the accessors are exercised on unaligned buffers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_types.h"

TEST_CASE(le_accessors)
{
    uint8_t buf[16];

    memset(buf, 0, sizeof(buf));

    mv_put_le16(buf, 0x1234);
    CHECK_EQ(buf[0], 0x34);
    CHECK_EQ(buf[1], 0x12);
    CHECK_EQ(mv_get_le16(buf), 0x1234);

    mv_put_le32(buf, 0xdeadbeefu);
    CHECK_EQ(buf[0], 0xef);
    CHECK_EQ(buf[1], 0xbe);
    CHECK_EQ(buf[2], 0xad);
    CHECK_EQ(buf[3], 0xde);
    CHECK_EQ(mv_get_le32(buf), 0xdeadbeefu);

    /* Unaligned access must behave identically. */
    mv_put_le32(buf + 1, 0x01020304u);
    CHECK_EQ(mv_get_le32(buf + 1), 0x01020304u);
    CHECK_EQ(buf[1], 0x04);
    CHECK_EQ(buf[4], 0x01);

    /* Overlapping write: bytes 3..4 become 0xff, so the word at offset 1 is
     * {0x04, 0x03} -> 0x0304. */
    mv_put_le16(buf + 3, 0xffff);
    CHECK_EQ(mv_get_le16(buf + 3), 0xffff);
    CHECK_EQ(mv_get_le16(buf + 1), 0x0304);

    /* Big-endian readers are used for 802.11 information elements. */
    buf[0] = 0x01;
    buf[1] = 0x02;
    CHECK_EQ(mv_get_be16(buf), 0x0102);

    /* Round-trip extremes. */
    mv_put_le16(buf, 0);
    CHECK_EQ(mv_get_le16(buf), 0);
    mv_put_le32(buf, 0xffffffffu);
    CHECK_EQ(mv_get_le32(buf), 0xffffffffu);
}
