/*
 * MarvellAirPort - host-side firmware image inspector.
 *
 * Walks the download record chain of an 8897 firmware file and prints the
 * offset at which the Wi-Fi payload starts, without a card and without a Mac.
 * Useful to confirm that a blob obtained from a vendor package is the expected
 * image before it is dropped into the bundle.
 *
 * The structural invariants checked here are the ones the driver relies on:
 * the chain must consume the file exactly, records must be one of
 * CMD_1/4/5/6/7, and the last record of a complete image must be CMD_4.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "marvell/mv_fw.h"

#define MAX_DUMP 16

static const char *cmd_name(uint32_t cmd)
{
    switch (cmd) {
    case MV_FW_CMD_1:
        return "CMD_1";
    case MV_FW_CMD_4:
        return "CMD_4";
    case MV_FW_CMD_5:
        return "CMD_5";
    case MV_FW_CMD_6:
        return "CMD_6";
    case MV_FW_CMD_7:
        return "CMD_7";
    default:
        return "?";
    }
}

int main(int argc, char **argv)
{
    FILE *f;
    long size;
    uint8_t *buf;
    mv_fw_iter_t it;
    mv_fw_block_t blk;
    mv_status_t st;
    size_t offset = 0;
    uint32_t records = 0, segments = 0, payload_blocks = 0;
    uint64_t payload = 0;
    int terminated = 0, dump = 1;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--quiet") == 0)
            dump = 0;
    }

    if (argc < 2) {
        fprintf(stderr, "usage: %s <firmware-image> [--quiet]\n", argv[0]);
        return 2;
    }

    f = fopen(argv[1], "rb");
    if (f == NULL) {
        fprintf(stderr, "error: cannot open %s\n", argv[1]);
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fprintf(stderr, "error: cannot seek\n");
        fclose(f);
        return 1;
    }
    size = ftell(f);
    if (size <= 0) {
        fprintf(stderr, "error: empty or unreadable file\n");
        fclose(f);
        return 1;
    }
    rewind(f);

    buf = (uint8_t *)malloc((size_t)size);
    if (buf == NULL) {
        fprintf(stderr, "error: out of memory\n");
        fclose(f);
        return 1;
    }
    if (fread(buf, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "error: short read\n");
        free(buf);
        fclose(f);
        return 1;
    }
    fclose(f);

    printf("image      : %s\n", argv[1]);
    printf("size       : %ld bytes\n", size);

    st = mv_fw_wifi_offset(buf, (size_t)size, &offset);
    if (st != MV_OK) {
        printf("chain      : INVALID (%s)\n", mv_status_name(st));
        free(buf);
        return 1;
    }
    printf("wifi offset: 0x%zx (%s)\n", offset,
           offset == 0 ? "Wi-Fi-only image" : "payload inside a combo image");
    printf("payload    : %zu bytes, %u download transfers of %d bytes\n",
           (size_t)size - offset,
           mv_fw_transfer_count((size_t)size - offset), MV_FW_DNLD_BLOCK);

    if (dump)
        printf("\n%-5s %-6s %-11s %-9s %-11s %s\n", "#", "cmd", "base_addr",
               "length", "crc", "offset");

    mv_fw_iter_init(&it, buf, (size_t)size);
    for (;;) {
        size_t at = it.off;

        st = mv_fw_iter_next(&it, &blk);
        if (st == MV_EAGAIN)
            break;
        if (st != MV_OK) {
            printf("record chain ends with an error at 0x%zx: %s\n", at,
                   mv_status_name(st));
            free(buf);
            return 1;
        }

        if (dump && (records < MAX_DUMP || mv_fw_block_is_marker(&blk)))
            printf("%-5u %-6s 0x%08x %-9u 0x%08x 0x%zx\n", records,
                   cmd_name(blk.dnld_cmd), blk.base_addr, blk.data_length,
                   blk.crc, at);
        else if (dump && records == MAX_DUMP)
            printf("      ...\n");

        records++;
        if (mv_fw_block_is_marker(&blk)) {
            if (blk.dnld_cmd == MV_FW_CMD_6)
                segments++;
            if (mv_fw_block_is_end(&blk))
                terminated = 1;
        } else {
            payload_blocks++;
            payload += blk.data_length;
        }
    }

    printf("\nrecords    : %u (%u payload blocks, %u segment separators)\n",
           records, payload_blocks, segments);
    printf("payload    : %llu bytes in %u blocks\n",
           (unsigned long long)payload, payload_blocks);
    printf("chain end  : 0x%zx of 0x%lx\n", it.off, (unsigned long)size);
    printf("terminator : %s\n", terminated ? "CMD_4 found" : "MISSING");
    printf("coverage   : %s\n",
           it.off == (size_t)size ? "exact (no trailing bytes)" : "MISMATCH");

    free(buf);
    return (it.off == (size_t)size && terminated) ? 0 : 1;
}
