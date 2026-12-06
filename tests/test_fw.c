/*
 * MarvellAirPort - firmware image parsing tests.
 *
 * Blobs are synthesised to the layout verified against the shipping 88W8897
 * image; no vendor binary is needed (and none is redistributed with this
 * project).  The real image is checked separately by test_fw_real.c when it
 * happens to be present locally.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_fw.h"
#include "marvell/mv_types.h"

/* Writes one firmware record at buf+off, returns the new offset. */
static size_t put_block(uint8_t *buf, size_t off, uint32_t cmd, uint32_t addr,
                        const uint8_t *data, uint32_t len)
{
    uint8_t *p = buf + off;
    uint32_t i;

    mv_put_le32(p, cmd);
    mv_put_le32(p + 4, addr);
    mv_put_le32(p + 8, len);
    mv_put_le32(p + 12, 0xdeadbeefu);
    for (i = 0; i < len; i++)
        p[MV_FW_BLOCK_HDR + i] = data ? data[i] : (uint8_t)(i & 0xff);
    return off + MV_FW_BLOCK_HDR + len;
}

TEST_CASE(fw_iter_blocks)
{
    uint8_t buf[512];
    mv_fw_iter_t it;
    mv_fw_block_t blk;
    size_t end;
    mv_status_t st;

    end = put_block(buf, 0, MV_FW_CMD_1, 0x00100000, NULL, 40);
    end = put_block(buf, end, MV_FW_CMD_1, 0x00101000, NULL, 8);

    mv_fw_iter_init(&it, buf, end);

    st = mv_fw_iter_next(&it, &blk);
    CHECK_EQ(st, MV_OK);
    CHECK_EQ(blk.dnld_cmd, MV_FW_CMD_1);
    CHECK_EQ(blk.base_addr, 0x00100000u);
    CHECK_EQ(blk.data_length, 40);
    CHECK_EQ(blk.crc, 0xdeadbeefu);
    CHECK_EQ(blk.data[0], 0);
    CHECK_EQ(blk.data[39], 39);
    CHECK_EQ(blk.data, buf + MV_FW_BLOCK_HDR);
    CHECK_EQ(mv_fw_block_is_marker(&blk), 0);
    CHECK_EQ(mv_fw_block_is_end(&blk), 0);

    st = mv_fw_iter_next(&it, &blk);
    CHECK_EQ(st, MV_OK);
    CHECK_EQ(blk.base_addr, 0x00101000u);
    CHECK_EQ(blk.data_length, 8);

    st = mv_fw_iter_next(&it, &blk);
    CHECK_EQ(st, MV_EAGAIN);
}

TEST_CASE(fw_iter_rejects_bad)
{
    uint8_t buf[128];
    mv_fw_iter_t it;
    mv_fw_block_t blk;
    size_t end;

    /* Header cut short. */
    memset(buf, 0, sizeof(buf));
    mv_fw_iter_init(&it, buf, 10);
    CHECK_EQ(mv_fw_iter_next(&it, &blk), MV_EBADMSG);

    /* data_length runs past the buffer. */
    end = put_block(buf, 0, MV_FW_CMD_1, 0, NULL, 16);
    mv_put_le32(buf + 8, 0xffffff00u);
    mv_fw_iter_init(&it, buf, end);
    CHECK_EQ(mv_fw_iter_next(&it, &blk), MV_EBADMSG);

    /* Zero-length image reports a clean end. */
    mv_fw_iter_init(&it, buf, 0);
    CHECK_EQ(mv_fw_iter_next(&it, &blk), MV_EAGAIN);
}

TEST_CASE(fw_wifi_only)
{
    uint8_t buf[1024];
    size_t end, off = 0;
    uint8_t big[300];

    memset(big, 0x5a, sizeof(big));
    end = put_block(buf, 0, MV_FW_CMD_1, 0x00100000, big, sizeof(big));
    end = put_block(buf, end, MV_FW_CMD_1, 0x00110000, big, 100);

    CHECK_EQ(mv_fw_wifi_offset(buf, end, &off), MV_OK);
    CHECK_EQ(off, 0);
}

TEST_CASE(fw_combo_cmd6)
{
    uint8_t buf[1024];
    size_t end, off = 0;
    size_t after_cmd6;

    end = put_block(buf, 0, MV_FW_CMD_5, 0, NULL, 32);
    end = put_block(buf, end, MV_FW_CMD_6, 0, NULL, 48);
    after_cmd6 = end;
    end = put_block(buf, end, MV_FW_CMD_1, 0x00100000, NULL, 64);

    CHECK_EQ(mv_fw_wifi_offset(buf, end, &off), MV_OK);
    CHECK_EQ(off, after_cmd6);
}

TEST_CASE(fw_combo_cmd7_then_cmd1)
{
    uint8_t buf[1024];
    size_t end, off = 0;
    size_t after_cmd6;

    end = put_block(buf, 0, MV_FW_CMD_5, 0, NULL, 8);
    end = put_block(buf, end, MV_FW_CMD_7, 0, NULL, 0);
    end = put_block(buf, end, MV_FW_CMD_1, 0, NULL, 16);
    end = put_block(buf, end, MV_FW_CMD_6, 0, NULL, 24);
    after_cmd6 = end;
    /* mwifiex treats a CMD_6 that ends the file as an error: there must be
     * Wi-Fi payload after it. */
    end = put_block(buf, end, MV_FW_CMD_1, 0x00100000, NULL, 64);

    CHECK_EQ(mv_fw_wifi_offset(buf, end, &off), MV_OK);
    CHECK_EQ(off, after_cmd6);
}

TEST_CASE(fw_rejects_invalid)
{
    uint8_t buf[1024];
    size_t end, off = 0;

    /* CMD_1 after CMD_5 without an intervening CMD_7. */
    end = put_block(buf, 0, MV_FW_CMD_5, 0, NULL, 8);
    end = put_block(buf, end, MV_FW_CMD_1, 0, NULL, 16);
    CHECK_EQ(mv_fw_wifi_offset(buf, end, &off), MV_EBADMSG);

    /* Unknown command. */
    end = put_block(buf, 0, 0x42, 0, NULL, 8);
    CHECK_EQ(mv_fw_wifi_offset(buf, end, &off), MV_EBADMSG);

    /* CMD_6 whose payload ends exactly at the end of the buffer. */
    end = put_block(buf, 0, MV_FW_CMD_6, 0, NULL, 16);
    CHECK_EQ(mv_fw_wifi_offset(buf, end, &off), MV_EBADMSG);

    /* Empty image. */
    CHECK_EQ(mv_fw_wifi_offset(buf, 0, &off), MV_EINVAL);
}

/*
 * The shape of the shipping image: a CMD_1 segment, a zero-length CMD_6
 * separator, a second CMD_1 segment, and a zero-length CMD_4 terminator.
 * Every record must be reachable and the chain must land exactly on the end.
 */
TEST_CASE(fw_segmented_image)
{
    uint8_t buf[2048];
    mv_fw_iter_t it;
    mv_fw_block_t blk;
    size_t end = 0, payload = 0;
    int records = 0, markers = 0, segs = 0, ended = 0;
    mv_status_t st;

    end = put_block(buf, end, MV_FW_CMD_1, 0xa0000000u, NULL, 100);
    end = put_block(buf, end, MV_FW_CMD_1, 0xa0000000u + 96u, NULL, 100);
    end = put_block(buf, end, MV_FW_CMD_6, 0, NULL, 0);      /* separator */
    end = put_block(buf, end, MV_FW_CMD_1, 0, NULL, 60);
    end = put_block(buf, end, MV_FW_CMD_4, 0, NULL, 0);      /* terminator */

    mv_fw_iter_init(&it, buf, end);
    while ((st = mv_fw_iter_next(&it, &blk)) == MV_OK) {
        records++;
        if (mv_fw_block_is_marker(&blk)) {
            markers++;
            CHECK(blk.data == NULL);
            if (blk.dnld_cmd == MV_FW_CMD_6)
                segs++;
            if (mv_fw_block_is_end(&blk))
                ended = 1;
        } else {
            payload += blk.data_length;
            CHECK(blk.data != NULL);
        }
    }

    CHECK_EQ(st, MV_EAGAIN);
    CHECK_EQ(records, 5);
    CHECK_EQ(markers, 2);
    CHECK_EQ(segs, 1);
    CHECK_EQ(ended, 1);
    CHECK_EQ(payload, 260);
    CHECK_EQ(it.off, end);

    /* A Wi-Fi-only image with this shape still streams from byte 0. */
    {
        size_t off = 1234;
        CHECK_EQ(mv_fw_wifi_offset(buf, end, &off), MV_OK);
        CHECK_EQ(off, 0);
    }
}

TEST_CASE(fw_transfer_count)
{
    CHECK_EQ(mv_fw_transfer_count(0), 0);
    CHECK_EQ(mv_fw_transfer_count(1), 1);
    CHECK_EQ(mv_fw_transfer_count(256), 1);
    CHECK_EQ(mv_fw_transfer_count(257), 2);
    /* The shipping 8897 image is 723540 bytes -> 2827 transfers. */
    CHECK_EQ(mv_fw_transfer_count(723540), 2827);
}
