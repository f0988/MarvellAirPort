/*
 * MarvellAirPort - validation against the real 88W8897 firmware image.
 *
 * The vendor image is not redistributed by this project and is not needed to
 * build or test the driver; this test runs only when a copy happens to be in
 * firmware/ (the location documented in firmware/README.md).  It exists
 * because the image structure was derived from that file, and a claim about
 * real firmware should be checkable rather than taken on trust.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include <stdio.h>
#include <stdlib.h>

#include "marvell/mv_fw.h"
#include "marvell/mv_types.h"

#define REAL_IMAGE   "firmware/pcie8897_uapsta.bin"
#define REAL_SIZE    723540u
#define REAL_RECORDS 1382u   /* 1380 payload records + CMD_6 + CMD_4 */
#define REAL_BLOCKS  1380u
#define REAL_PAYLOAD 701428u

TEST_CASE(fw_real_image)
{
    FILE *f;
    long size;
    uint8_t *buf;
    size_t got, off = 0;
    mv_fw_iter_t it;
    mv_fw_block_t blk;
    mv_status_t st;
    uint32_t records = 0, blocks = 0;
    uint64_t payload = 0;
    int separators = 0, terminator = 0;

    f = fopen(REAL_IMAGE, "rb");
    if (!f) {
        printf("  (skipped: %s not present)\n", REAL_IMAGE);
        CHECK(1);
        return;
    }

    if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0) {
        fclose(f);
        CHECK(0);
        return;
    }
    rewind(f);

    buf = (uint8_t *)malloc((size_t)size);
    CHECK(buf != NULL);
    if (!buf) {
        fclose(f);
        return;
    }
    got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    CHECK_EQ(got, (size_t)size);

    /* A Wi-Fi-only image streams from byte 0. */
    CHECK_EQ(mv_fw_wifi_offset(buf, (size_t)size, &off), MV_OK);
    CHECK_EQ(off, 0);

    mv_fw_iter_init(&it, buf, (size_t)size);
    while ((st = mv_fw_iter_next(&it, &blk)) == MV_OK) {
        records++;
        if (blk.data_length == 0) {
            if (blk.dnld_cmd == MV_FW_CMD_6)
                separators++;
            if (mv_fw_block_is_end(&blk))
                terminator = 1;
        } else {
            blocks++;
            payload += blk.data_length;
        }
    }

    /* The chain must consume the file exactly, whatever the image is. */
    CHECK_EQ(st, MV_EAGAIN);
    CHECK_EQ(it.off, (size_t)size);
    CHECK_EQ(terminator, 1);
    CHECK(separators >= 1);
    CHECK(payload > 0);

    if ((unsigned long)size == REAL_SIZE) {
        /* Values observed on the shipping B0 image. */
        CHECK_EQ(records, REAL_RECORDS);
        CHECK_EQ(blocks, REAL_BLOCKS);
        CHECK_EQ(separators, 1);
        CHECK_EQ(payload, (uint64_t)REAL_PAYLOAD);
        CHECK_EQ(mv_fw_transfer_count((size_t)size), 2827u);
        /* Payload plus headers must equal the file size: no trailing slack. */
        CHECK_EQ(payload + (uint64_t)records * MV_FW_HDR_SIZE, (uint64_t)size);
    } else {
        printf("  (image is %ld bytes, not the 723540-byte B0 image; "
               "structure checked only)\n", size);
    }

    free(buf);
}
