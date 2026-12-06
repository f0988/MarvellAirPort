/*
 * MarvellAirPort - host command builder and response parser tests.
 *
 * Every expected byte sequence below was derived by hand from the mwifiex
 * reference implementation in _src/ (file:line in the comments), not from
 * this driver's output.  If one of these tests fails, the builder and the
 * reference disagree; neither side is allowed to win quietly.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>

#include "marvell/mv_cmd.h"
#include "mv_test.h"

/* ---- helpers ---------------------------------------------------------- */

static void print_hex(const char *label, const uint8_t *p, size_t len)
{
    size_t i;

    printf("    %s:", label);
    for (i = 0; i < len; i++)
        printf(" %02x", p[i]);
    printf("\n");
}

static void check_bytes(const char *label, const uint8_t *got,
                        const uint8_t *want, size_t len)
{
    if (memcmp(got, want, len) != 0) {
        printf("  %s:\n", label);
        print_hex("want", want, len);
        print_hex("got ", got, len);
    }
    CHECK_MEM(got, want, len);
}

/* 1 when buf[from..len) still holds value, i.e. the builder wrote exactly
 * `from` bytes and nothing past them. */
static int unchanged_after(const uint8_t *buf, size_t from, size_t len,
                           uint8_t value)
{
    size_t i;

    for (i = from; i < len; i++) {
        if (buf[i] != value)
            return 0;
    }
    return 1;
}

/* ---- FUNC_INIT / FUNC_SHUTDOWN ---------------------------------------- */

TEST_CASE(cmd_func_init)
{
    uint8_t buf[16];
    static const uint8_t want[MV_CMD_FUNC_LEN] = {
        0xa9, 0x00,  /* HostCmd_CMD_FUNC_INIT, fw.h */
        0x08, 0x00,  /* size 8: no payload, sta_cmd.c:2188-2190 */
        0x2a, 0x00,  /* seq_num */
        0x00, 0x00   /* result */
    };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_func_init(buf, sizeof(buf), 0x002au);
    CHECK_EQ(n, MV_CMD_FUNC_LEN);
    check_bytes("FUNC_INIT", buf, want, sizeof(want));
    CHECK(unchanged_after(buf, MV_CMD_FUNC_LEN, sizeof(buf), 0xa5));
}

TEST_CASE(cmd_func_shutdown)
{
    uint8_t buf[16];
    static const uint8_t want[MV_CMD_FUNC_LEN] = {
        0xaa, 0x00,  /* HostCmd_CMD_FUNC_SHUTDOWN */
        0x08, 0x00,
        0x01, 0x00,
        0x00, 0x00
    };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_func_shutdown(buf, sizeof(buf), 0x0001u);
    CHECK_EQ(n, MV_CMD_FUNC_LEN);
    check_bytes("FUNC_SHUTDOWN", buf, want, sizeof(want));
    CHECK(unchanged_after(buf, MV_CMD_FUNC_LEN, sizeof(buf), 0xa5));
}

/* ---- GET_HW_SPEC ------------------------------------------------------- */

TEST_CASE(cmd_get_hw_spec)
{
    uint8_t buf[MV_CMD_HW_SPEC_LEN + 8];
    size_t i;
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_get_hw_spec(buf, sizeof(buf), 0x0102u);
    CHECK_EQ(n, MV_CMD_HW_SPEC_LEN);              /* 71 = 8 + 63 */
    CHECK_EQ(mv_get_le16(buf), MV_CMD_GET_HW_SPEC);
    CHECK_EQ(mv_get_le16(buf + 2), MV_CMD_HW_SPEC_LEN);
    CHECK_EQ(mv_get_le16(buf + 4), 0x0102);
    CHECK_EQ(mv_get_le16(buf + 6), 0);

    /* The whole 63-byte host_cmd_ds_get_hw_spec payload is zero: this
     * builder has no MAC argument, so permanent_addr (+8) stays zero and
     * the firmware fills it into the response (cmdevt.c:1655-1662). */
    for (i = MV_CMD_HDR_LEN; i < MV_CMD_HW_SPEC_LEN; i++)
        CHECK_EQ(buf[i], 0);

    CHECK(unchanged_after(buf, MV_CMD_HW_SPEC_LEN, sizeof(buf), 0xa5));
}

/* ---- MAC_CONTROL ------------------------------------------------------- */

TEST_CASE(cmd_mac_control)
{
    uint8_t buf[24];
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_mac_control(buf, sizeof(buf), 0x0003u,
                           MV_ACT_MAC_RX_ON | MV_ACT_MAC_TX_ON);
    CHECK_EQ(n, MV_CMD_MAC_CONTROL_LEN);          /* 12 = 8 + 4 */
    CHECK_EQ(mv_get_le16(buf), MV_CMD_MAC_CONTROL);
    CHECK_EQ(mv_get_le16(buf + 2), MV_CMD_MAC_CONTROL_LEN);
    CHECK_EQ(mv_get_le16(buf + 4), 0x0003);
    CHECK_EQ(mv_get_le16(buf + 6), 0);
    CHECK_EQ(mv_get_le32(buf + 8), 0x00000003u);  /* le32 bitmap at +8 */
    CHECK(unchanged_after(buf, MV_CMD_MAC_CONTROL_LEN, sizeof(buf), 0xa5));

    /* A flag above bit 15 must survive whole: BIT(16) is 0x00010000 and is
     * part of the same little-endian u32 (fw.h:473). */
    n = mv_cmd_mac_control(buf, sizeof(buf), 0x0004u,
                           MV_ACT_MAC_DYNAMIC_BW_ENABLE |
                               MV_ACT_MAC_PROMISCUOUS_ENABLE);
    CHECK_EQ(n, MV_CMD_MAC_CONTROL_LEN);
    CHECK_EQ(mv_get_le32(buf + 8), 0x00010080u);
}

/* ---- 802_11_SCAN ------------------------------------------------------- */

TEST_CASE(cmd_scan_directed)
{
    uint8_t buf[64];
    static const uint8_t ssid[4] = { 't', 'e', 's', 't' };
    static const uint8_t want[35] = {
        /* host command header */
        0x06, 0x00,                 /* HostCmd_CMD_802_11_SCAN          */
        0x23, 0x00,                 /* size 35 = 8 + 7 + 9 + 11         */
        0x07, 0x00,                 /* seq_num                          */
        0x00, 0x00,                 /* result                           */
        /* struct host_cmd_ds_802_11_scan fixed part, fw.h:1627-1631:
         * bss_mode + bssid[6].  The BSSID is all zero on purpose: mwifiex
         * emits a BSSID filter TLV only for a BSSID-specific scan
         * (scan.c:884-893) and this builder never does. */
        0x03,                       /* bss_mode = HostCmd_BSS_MODE_ANY  */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        /* wildcard_ssid_params, fw.h:880-884 (scan.c:898-927):
         * directed SSID => max_ssid_length = 0 */
        0x12, 0x01,                 /* TLV_TYPE_WILDCARDSSID 0x0112     */
        0x05, 0x00,                 /* len = 1 + ssid_len = 5           */
        0x00,                       /* max_ssid_length                  */
        't', 'e', 's', 't',
        /* chan_list_param_set with one chan_scan_param_set, fw.h:796-807:
         * one channel, DISABLE_CHAN_FILT, 40 ms active dwell */
        0x01, 0x01,                 /* TLV_TYPE_CHANLIST 0x0101         */
        0x07, 0x00,                 /* len = 7 (one entry, no padding)  */
        0x00,                       /* radio_type BG (channel <= 14)    */
        0x06,                       /* channel 6                        */
        0x02,                       /* DISABLE_CHAN_FILT, scan.c:1082   */
        0x28, 0x00,                 /* min_scan_time 40 ms, init.c:241  */
        0x28, 0x00                  /* max_scan_time 40 ms              */
    };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_802_11_scan(buf, sizeof(buf), 0x0007u, ssid, 4,
                           MV_BSS_MODE_ANY, 6);
    CHECK_EQ(n, (int)sizeof(want));
    check_bytes("scan directed", buf, want, sizeof(want));
    CHECK(unchanged_after(buf, sizeof(want), sizeof(buf), 0xa5));
}

TEST_CASE(cmd_scan_wildcard)
{
    uint8_t buf[40];
    static const uint8_t want[31] = {
        0x06, 0x00,
        0x1f, 0x00,                 /* size 31 = 8 + 7 + 5 + 11          */
        0x08, 0x00,
        0x00, 0x00,
        0x01,                       /* bss_mode = INFRA                  */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x12, 0x01,
        0x01, 0x00,                 /* len = 1: only max_ssid_length     */
        0x20,                       /* 32 = IEEE80211_MAX_SSID_LEN      */
        0x01, 0x01,
        0x07, 0x00,
        0x01,                       /* radio_type A: channel 36 > 14    */
        0x24,                       /* channel 36                       */
        0x02,
        0x28, 0x00,
        0x28, 0x00
    };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_802_11_scan(buf, sizeof(buf), 0x0008u, NULL, 0,
                           MV_BSS_MODE_INFRA, 36);
    CHECK_EQ(n, (int)sizeof(want));
    check_bytes("scan wildcard", buf, want, sizeof(want));
    CHECK(unchanged_after(buf, sizeof(want), sizeof(buf), 0xa5));
}

TEST_CASE(cmd_scan_invalid)
{
    uint8_t buf[64];
    uint8_t copy[64];
    static const uint8_t ssid[4] = { 't', 'e', 's', 't' };

    memset(buf, 0x5a, sizeof(buf));
    memcpy(copy, buf, sizeof(buf));

    /* SSID longer than IEEE80211_MAX_SSID_LEN (32) is not encodable. */
    CHECK_EQ(mv_cmd_802_11_scan(buf, sizeof(buf), 1u, ssid, 33,
                                MV_BSS_MODE_ANY, 6),
             MV_EINVAL);
    /* A length without a pointer. */
    CHECK_EQ(mv_cmd_802_11_scan(buf, sizeof(buf), 1u, NULL, 4,
                                MV_BSS_MODE_ANY, 6),
             MV_EINVAL);
    /* Channel 0 is not a channel. */
    CHECK_EQ(mv_cmd_802_11_scan(buf, sizeof(buf), 1u, ssid, 4,
                                MV_BSS_MODE_ANY, 0),
             MV_EINVAL);
    CHECK(memcmp(buf, copy, sizeof(buf)) == 0);
}

/* ---- 802_11_RSSI_INFO -------------------------------------------------- */

TEST_CASE(cmd_rssi_info)
{
    uint8_t buf[MV_CMD_RSSI_INFO_LEN + 8];
    size_t i;
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_802_11_rssi_info(buf, sizeof(buf), 0x0005u);
    CHECK_EQ(n, MV_CMD_RSSI_INFO_LEN);            /* 40 = 8 + 32 */
    CHECK_EQ(mv_get_le16(buf), MV_CMD_RSSI_INFO);
    CHECK_EQ(mv_get_le16(buf + 2), MV_CMD_RSSI_INFO_LEN);
    CHECK_EQ(mv_get_le16(buf + 4), 0x0005);
    CHECK_EQ(mv_get_le16(buf + 6), 0);

    /* host_cmd_ds_802_11_rssi_info, fw.h:1137-1143, sta_cmd.c:34-56 */
    CHECK_EQ(mv_get_le16(buf + 8), MV_ACT_GEN_GET);   /* action           */
    CHECK_EQ(mv_get_le16(buf + 10), 8);                /* ndata avg factor */
    CHECK_EQ(mv_get_le16(buf + 12), 8);                /* nbcn avg factor  */

    /* reserved[9] and reserved_1 stay zero */
    for (i = MV_CMD_HDR_LEN + 6u; i < MV_CMD_RSSI_INFO_LEN; i++)
        CHECK_EQ(buf[i], 0);

    CHECK(unchanged_after(buf, MV_CMD_RSSI_INFO_LEN, sizeof(buf), 0xa5));
}

/* ---- 802_11_KEY_MATERIAL v2 -------------------------------------------- */

/*
 * WPA2 CCMP PTK install, peer 00:11:22:33:44:55, key index 0, key bytes
 * 00..0f, PN 00:00:00:00:00:00:00:01.  Byte for byte from
 * mwifiex_cmd_802_11_key_material_v2 (sta_cmd.c:626-786) and
 * mwifiex_set_aes_key_v2 (sta_cmd.c:569-616):
 *
 *   key_info = ENABLED | UNICAST | TX_KEY | RX_KEY | DEFAULT   (0x003e)
 *   TLV len  = KEY_PARAMS_FIXED_LEN + sizeof(mwifiex_aes_param) = 52
 *   command  = 8 header + 2 action + 4 TLV header + 52 = 66
 */
TEST_CASE(cmd_key_ptk)
{
    uint8_t buf[MV_CMD_KEY_MATERIAL_LEN + 8];
    uint8_t want_no_pn[MV_CMD_KEY_MATERIAL_LEN];
    static const uint8_t peer[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t key[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
    };
    static const uint8_t pn[8] = { 0x00, 0x00, 0x00, 0x00,
                                   0x00, 0x00, 0x00, 0x01 };
    static const uint8_t want[MV_CMD_KEY_MATERIAL_LEN] = {
        /* host command header */
        0x5e, 0x00,                 /* HostCmd_CMD_802_11_KEY_MATERIAL   */
        0x42, 0x00,                 /* size 66, header included          */
        0x34, 0x12,                 /* seq_num                           */
        0x00, 0x00,                 /* result                            */
        /* action (sta_cmd.c:683) */
        0x01, 0x00,                 /* HostCmd_ACT_GEN_SET               */
        /* mwifiex_ie_type_key_param_set_v2, fw.h:1006-1020 */
        0x9c, 0x01,                 /* TLV_TYPE_KEY_PARAM_V2 0x019c      */
        0x34, 0x00,                 /* len 52 = 10 + sizeof(aes_param)   */
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55,
        0x00,                       /* key_idx & KEY_INDEX_MASK          */
        0x02,                       /* KEY_TYPE_ID_AES                   */
        0x3e, 0x00,                 /* key_info, le16                    */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
        0x10, 0x00,                 /* aes.key_len = 16                  */
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        /* aes.key[32] is 32 bytes on the wire even for CCMP-128; mwifiex
         * zeroes the TLV and copies key_len bytes (sta_cmd.c:599-607,
         * 665-666), so the remaining 16 bytes are zero. */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_key_material_ptk(buf, sizeof(buf), 0x1234u, peer, 0, key,
                                (uint8_t)sizeof(key), pn);
    CHECK_EQ(n, MV_CMD_KEY_MATERIAL_LEN);
    check_bytes("key PTK", buf, want, sizeof(want));
    CHECK(unchanged_after(buf, MV_CMD_KEY_MATERIAL_LEN, sizeof(buf), 0xa5));

    /* pn8 == NULL mirrors mwifiex's is_rx_seq_valid == false: the PN field
     * stays zero rather than being invented. */
    memcpy(want_no_pn, want, sizeof(want_no_pn));
    memset(want_no_pn + MV_CMD_KEY_TLV_OFFSET + 14, 0, MV_KEY_PN_LEN);
    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_key_material_ptk(buf, sizeof(buf), 0x1234u, peer, 0, key,
                                (uint8_t)sizeof(key), NULL);
    CHECK_EQ(n, MV_CMD_KEY_MATERIAL_LEN);
    check_bytes("key PTK no PN", buf, want_no_pn, sizeof(want_no_pn));

    /* key_idx is masked with KEY_INDEX_MASK (fw.h:101, sta_cmd.c:684). */
    n = mv_cmd_key_material_ptk(buf, sizeof(buf), 0x1234u, peer, 0xf3, key,
                                (uint8_t)sizeof(key), pn);
    CHECK_EQ(n, MV_CMD_KEY_MATERIAL_LEN);
    CHECK_EQ(buf[MV_CMD_KEY_TLV_OFFSET + 10], 0x03);
}

/*
 * GTK install, key index 2, key bytes 10..1f, broadcast peer, no PN.
 * Initial-install key_info = ENABLED | MCAST | RX_KEY | DEFAULT = 0x002d
 * (sta_cmd.c:722-725 then 756-759, with wpa_is_gtk_set still false until
 * the response handler runs, sta_cmdresp.c:602-634).
 */
TEST_CASE(cmd_key_gtk)
{
    uint8_t buf[MV_CMD_KEY_MATERIAL_LEN + 8];
    static const uint8_t key[16] = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f
    };
    static const uint8_t want[MV_CMD_KEY_MATERIAL_LEN] = {
        0x5e, 0x00,
        0x42, 0x00,
        0x09, 0x00,
        0x00, 0x00,
        0x01, 0x00,                 /* action SET                        */
        0x9c, 0x01,
        0x34, 0x00,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff,  /* group key address     */
        0x02,                       /* key_idx 2                         */
        0x02,                       /* KEY_TYPE_ID_AES                   */
        0x2d, 0x00,                 /* ENABLED|MCAST|RX_KEY|DEFAULT      */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x10, 0x00,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_key_material_gtk(buf, sizeof(buf), 0x0009u, 2, key,
                                (uint8_t)sizeof(key), NULL);
    CHECK_EQ(n, MV_CMD_KEY_MATERIAL_LEN);
    check_bytes("key GTK", buf, want, sizeof(want));
    CHECK(unchanged_after(buf, MV_CMD_KEY_MATERIAL_LEN, sizeof(buf), 0xa5));
}

TEST_CASE(cmd_key_invalid)
{
    uint8_t buf[MV_CMD_KEY_MATERIAL_LEN];
    uint8_t copy[MV_CMD_KEY_MATERIAL_LEN];
    static const uint8_t key[16] = { 0 };
    static const uint8_t peer[6] = { 1, 2, 3, 4, 5, 6 };

    memset(buf, 0x5a, sizeof(buf));
    memcpy(copy, buf, sizeof(buf));

    /* Only CCMP-128 is expressible through this builder. */
    CHECK_EQ(mv_cmd_key_material_ptk(buf, sizeof(buf), 1u, peer, 0, key, 32,
                                     NULL),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_key_material_ptk(buf, sizeof(buf), 1u, peer, 0, key, 0,
                                     NULL),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_key_material_gtk(buf, sizeof(buf), 1u, 0, key, 8, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_key_material_ptk(buf, sizeof(buf), 1u, NULL, 0, key, 16,
                                     NULL),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_key_material_ptk(buf, sizeof(buf), 1u, peer, 0, NULL, 16,
                                     NULL),
             MV_EINVAL);
    CHECK(memcmp(buf, copy, sizeof(buf)) == 0);
}

/* ---- capacity handling ------------------------------------------------- */

TEST_CASE(cmd_enospc)
{
    uint8_t buf[96];
    uint8_t copy[96];
    static const uint8_t key[16] = { 0 };
    static const uint8_t peer[6] = { 1, 2, 3, 4, 5, 6 };
    int n;

    memset(buf, 0x5a, sizeof(buf));
    memcpy(copy, buf, sizeof(buf));

    /* One byte short for every builder: MV_ENOSPC and not one byte written. */
    CHECK_EQ(mv_cmd_func_init(buf, MV_CMD_FUNC_LEN - 1u, 1u), MV_ENOSPC);
    CHECK_EQ(mv_cmd_func_shutdown(buf, MV_CMD_FUNC_LEN - 1u, 1u), MV_ENOSPC);
    CHECK_EQ(mv_cmd_get_hw_spec(buf, MV_CMD_HW_SPEC_LEN - 1u, 1u), MV_ENOSPC);
    CHECK_EQ(mv_cmd_mac_control(buf, MV_CMD_MAC_CONTROL_LEN - 1u, 1u, 0),
             MV_ENOSPC);
    CHECK_EQ(mv_cmd_802_11_rssi_info(buf, MV_CMD_RSSI_INFO_LEN - 1u, 1u),
             MV_ENOSPC);
    CHECK_EQ(mv_cmd_802_11_scan(buf, 30u, 1u, NULL, 0, MV_BSS_MODE_ANY, 6),
             MV_ENOSPC);
    CHECK_EQ(mv_cmd_key_material_ptk(buf, MV_CMD_KEY_MATERIAL_LEN - 1u, 1u,
                                     peer, 0, key, 16, NULL),
             MV_ENOSPC);
    CHECK_EQ(mv_cmd_key_material_gtk(buf, MV_CMD_KEY_MATERIAL_LEN - 1u, 1u,
                                     0, key, 16, NULL),
             MV_ENOSPC);
    CHECK(memcmp(buf, copy, sizeof(buf)) == 0);

    /* Exact fit is accepted and reports the full size. */
    CHECK_EQ(mv_cmd_func_init(buf, MV_CMD_FUNC_LEN, 1u), MV_CMD_FUNC_LEN);
    CHECK_EQ(mv_cmd_get_hw_spec(buf, MV_CMD_HW_SPEC_LEN, 1u),
             MV_CMD_HW_SPEC_LEN);
    CHECK_EQ(mv_cmd_802_11_rssi_info(buf, MV_CMD_RSSI_INFO_LEN, 1u),
             MV_CMD_RSSI_INFO_LEN);
    n = mv_cmd_802_11_scan(buf, 31u, 1u, NULL, 0, MV_BSS_MODE_ANY, 6);
    CHECK_EQ(n, 31);
    n = mv_cmd_key_material_ptk(buf, MV_CMD_KEY_MATERIAL_LEN, 1u, peer, 0,
                                key, 16, NULL);
    CHECK_EQ(n, MV_CMD_KEY_MATERIAL_LEN);

    /* NULL buffer is an argument error, not a capacity error. */
    CHECK_EQ(mv_cmd_func_init(NULL, 0, 1u), MV_EINVAL);
    CHECK_EQ(mv_cmd_get_hw_spec(NULL, 0, 1u), MV_EINVAL);
}

/* ---- GET_HW_SPEC response parser --------------------------------------- */

TEST_CASE(cmd_rsp_hw_spec)
{
    uint8_t body[MV_HW_SPEC_PAYLOAD_LEN + 8];
    static const uint8_t want_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    mv_hw_spec_t spec;

    memset(body, 0, sizeof(body));
    /* Fixed fields of struct host_cmd_ds_get_hw_spec, fw.h:1113-1135. */
    mv_put_le16(body + 0, 0x0002);          /* hw_if_version, not exposed */
    mv_put_le16(body + 2, 0x0001);          /* version, not exposed       */
    mv_put_le16(body + 4, 0x0000);          /* reserved                   */
    mv_put_le16(body + 6, 0x0004);          /* num_of_mcast_adr           */
    body[8] = 0x02;
    body[9] = 0x11;
    body[10] = 0x22;
    body[11] = 0x33;
    body[12] = 0x44;
    body[13] = 0x55;                        /* permanent_addr[6]          */
    mv_put_le16(body + 14, 0x0032);         /* region_code                */
    mv_put_le16(body + 16, 0x00a2);         /* number_of_antenna = 2 low nibble */
    mv_put_le32(body + 18, 0x002a3f11u);    /* fw_release_number          */
    mv_put_le32(body + 34, 0x0000a800u);    /* fw_cap_info                */

    /* Optional TLV tail, as mwifiex_ret_get_hw_spec() skips it
     * (cmdevt.c:1543-1555): header + 4 bytes. */
    mv_put_le16(body + 63, 0x0116);
    mv_put_le16(body + 65, 4);
    body[67] = 0x01;
    body[68] = 0x02;
    body[69] = 0x03;
    body[70] = 0x04;

    memset(&spec, 0xee, sizeof(spec));
    CHECK_EQ(mv_rsp_get_hw_spec(body, sizeof(body), &spec), MV_OK);
    CHECK_EQ(spec.fw_release[0], 0x11);     /* raw le32 bytes            */
    CHECK_EQ(spec.fw_release[1], 0x3f);
    CHECK_EQ(spec.fw_release[2], 0x2a);
    CHECK_EQ(spec.fw_release[3], 0x00);
    CHECK_EQ(mv_get_le32(spec.fw_release), 0x002a3f11u);
    CHECK_EQ(spec.hw_dev_id, 0);
    CHECK_EQ(spec.hw_rev, 0);
    CHECK_EQ(spec.fw_cap_info, 0x0000a800u);
    CHECK_MEM(spec.mac, want_mac, sizeof(want_mac));
    CHECK_EQ(spec.num_of_antenna, 2);
    CHECK_EQ(spec.region_code, 0x0032);

    /* A response with no TLV tail at all is the common case. */
    CHECK_EQ(mv_rsp_get_hw_spec(body, MV_HW_SPEC_PAYLOAD_LEN, &spec), MV_OK);
    CHECK_EQ(spec.fw_cap_info, 0x0000a800u);
}

TEST_CASE(cmd_rsp_hw_spec_bad)
{
    uint8_t body[MV_HW_SPEC_PAYLOAD_LEN + 8];
    mv_hw_spec_t spec;

    memset(body, 0, sizeof(body));

    CHECK_EQ(mv_rsp_get_hw_spec(NULL, 0, &spec), MV_EINVAL);
    CHECK_EQ(mv_rsp_get_hw_spec(body, sizeof(body), NULL), MV_EINVAL);
    CHECK_EQ(mv_rsp_get_hw_spec(body, MV_HW_SPEC_PAYLOAD_LEN - 1u, &spec),
             MV_EBADMSG);

    /* A trailing TLV whose length runs past the frame. */
    mv_put_le16(body + 63, 0x0116);
    mv_put_le16(body + 65, 8);
    CHECK_EQ(mv_rsp_get_hw_spec(body, 67, &spec), MV_EBADMSG);

    /* A partial TLV header (2 leftover bytes) is malformed too. */
    mv_put_le16(body + 63, 0x0116);
    CHECK_EQ(mv_rsp_get_hw_spec(body, 65, &spec), MV_EBADMSG);
}

/* ---- MAC_CONTROL response parser --------------------------------------- */

TEST_CASE(cmd_rsp_mac_control)
{
    uint8_t rsp[MV_CMD_HDR_LEN];
    uint32_t action = 0xdeadbeefu;

    memset(rsp, 0, sizeof(rsp));
    mv_put_le16(rsp, (uint16_t)(MV_CMD_MAC_CONTROL | MV_CMD_RET_BIT));
    mv_put_le16(rsp + 2, MV_CMD_HDR_LEN);

    CHECK_EQ(mv_rsp_mac_control(rsp, sizeof(rsp), &action), MV_ENOTSUP);
    CHECK_EQ(action, 0);

    /* The firmware response body is empty, so even a large buffer is
     * unparseable; the command layer must remember the bitmap it sent. */
    action = 0xdeadbeefu;
    CHECK_EQ(mv_rsp_mac_control(rsp, sizeof(rsp), NULL), MV_ENOTSUP);
    CHECK_EQ(mv_rsp_mac_control(NULL, 0, &action), MV_ENOTSUP);
    CHECK_EQ(action, 0);
}

/* ---- multi-channel 802_11_SCAN ---------------------------------------- */

TEST_CASE(cmd_scan_multi)
{
    uint8_t buf[96];
    static const uint8_t ssid[3] = { 'n', 'e', 't' };
    static const uint8_t bssid[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    static const mv_scan_chan_t chans[3] = {
        { 6, 0, 0 },       /* active, default 40 ms */
        { 149, 1, 0 },     /* passive, default 110 ms */
        { 1, 0, 128 }      /* active, explicit dwell */
    };
    static const uint8_t want[48] = {
        0x06, 0x00,
        0x30, 0x00,                 /* size 48 = 8 + 7 + 8 + 25         */
        0x0b, 0x00,
        0x00, 0x00,
        0x01,                       /* bss_mode = INFRA                  */
        0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee,  /* specific BSSID filter    */
        0x12, 0x01,                 /* WILDCARDSSID                      */
        0x04, 0x00,                 /* len = 1 + 3                       */
        0x00,                       /* directed SSID                     */
        'n', 'e', 't',
        0x01, 0x01,                 /* CHANLIST                          */
        0x15, 0x00,                 /* len = 3 * 7 = 21                  */
        0x00, 0x06, 0x02, 0x28, 0x00, 0x28, 0x00,  /* ch 6 active        */
        0x01, 0x95, 0x13, 0x6e, 0x00, 0x6e, 0x00,  /* ch 149 passive     */
        0x00, 0x01, 0x02, 0x80, 0x00, 0x80, 0x00   /* ch 1 dwell 128 ms  */
    };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_802_11_scan_multi(buf, sizeof(buf), 0x000bu, ssid, 3,
                                 MV_BSS_MODE_INFRA, bssid, chans, 3);
    CHECK_EQ(n, (int)sizeof(want));
    check_bytes("scan multi", buf, want, sizeof(want));
    CHECK(unchanged_after(buf, sizeof(want), sizeof(buf), 0xa5));

    /* The single-channel wrapper is exactly the same command with one
     * active channel and no BSSID filter. */
    {
        mv_scan_chan_t one = { 6, 0, 0 };
        uint8_t one_buf[64];

        memset(one_buf, 0xa5, sizeof(one_buf));
        n = mv_cmd_802_11_scan_multi(one_buf, sizeof(one_buf), 0x000bu,
                                     ssid, 3, MV_BSS_MODE_INFRA, NULL,
                                     &one, 1);
        CHECK_EQ(n, 34);
        CHECK_EQ(mv_get_le16(one_buf + 15), MV_TLV_TYPE_WILDCARDSSID);
        CHECK(unchanged_after(one_buf, 34, sizeof(one_buf), 0xa5));
    }
}

TEST_CASE(cmd_scan_multi_invalid)
{
    uint8_t buf[96];
    uint8_t copy[96];
    static const mv_scan_chan_t good = { 6, 0, 0 };
    static const mv_scan_chan_t zero = { 0, 0, 0 };
    mv_scan_chan_t many[MV_CMD_SCAN_MAX_CHANNELS + 1];
    size_t i;

    for (i = 0; i < MV_ARRAY_SIZE(many); i++) {
        many[i].channel = 1;
        many[i].passive = 0;
        many[i].dwell_ms = 0;
    }

    memset(buf, 0x5a, sizeof(buf));
    memcpy(copy, buf, sizeof(buf));

    CHECK_EQ(mv_cmd_802_11_scan_multi(buf, sizeof(buf), 1u, NULL, 0,
                                      MV_BSS_MODE_ANY, NULL, NULL, 1),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_802_11_scan_multi(buf, sizeof(buf), 1u, NULL, 0,
                                      MV_BSS_MODE_ANY, NULL, &good, 0),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_802_11_scan_multi(buf, sizeof(buf), 1u, NULL, 0,
                                      MV_BSS_MODE_ANY, NULL, many,
                                      MV_ARRAY_SIZE(many)),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_802_11_scan_multi(buf, sizeof(buf), 1u, NULL, 0,
                                      MV_BSS_MODE_ANY, NULL, &zero, 1),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_802_11_scan_multi(buf, sizeof(buf), 1u, NULL, 1,
                                      MV_BSS_MODE_ANY, NULL, &good, 1),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_802_11_scan_multi(buf, sizeof(buf), 1u, NULL,
                                      MV_CMD_SCAN_MAX_SSID_LEN + 1u,
                                      MV_BSS_MODE_ANY, NULL, &good, 1),
             MV_EINVAL);
    CHECK(memcmp(buf, copy, sizeof(buf)) == 0);

    /* Wildcard + one channel is 31 bytes; exact fit and one byte short. */
    CHECK_EQ(mv_cmd_802_11_scan_multi(buf, 30u, 1u, NULL, 0,
                                      MV_BSS_MODE_ANY, NULL, &good, 1),
             MV_ENOSPC);
    CHECK_EQ(mv_cmd_802_11_scan_multi(buf, 31u, 1u, NULL, 0,
                                      MV_BSS_MODE_ANY, NULL, &good, 1),
             31);
}

/* ---- 802_11_RSSI_INFO response parser ---------------------------------- */

TEST_CASE(cmd_rsp_rssi_info)
{
    uint8_t body[MV_RSSI_INFO_RSP_LEN + 4];
    mv_rssi_info_t info;

    memset(body, 0, sizeof(body));
    mv_put_le16(body + 0, 0x0000);          /* action GET                 */
    mv_put_le16(body + 2, 8);               /* ndata average factor       */
    mv_put_le16(body + 4, 8);               /* nbcn average factor        */
    mv_put_le16(body + 6, (uint16_t)-55);   /* data_rssi_last             */
    mv_put_le16(body + 8, (uint16_t)-95);   /* data_nf_last               */
    mv_put_le16(body + 10, (uint16_t)-60);  /* data_rssi_avg              */
    mv_put_le16(body + 12, (uint16_t)-96);  /* data_nf_avg                */
    mv_put_le16(body + 14, (uint16_t)-50);  /* bcn_rssi_last              */
    mv_put_le16(body + 16, (uint16_t)-96);  /* bcn_nf_last                */
    mv_put_le16(body + 18, (uint16_t)-52);  /* bcn_rssi_avg               */
    mv_put_le16(body + 20, (uint16_t)-97);  /* bcn_nf_avg                 */
    /* tsf_bcn, le64 at +22 */
    body[22] = 0x88; body[23] = 0x77; body[24] = 0x66; body[25] = 0x55;
    body[26] = 0x44; body[27] = 0x33; body[28] = 0x22; body[29] = 0x11;

    memset(&info, 0xee, sizeof(info));
    CHECK_EQ(mv_rsp_rssi_info(body, sizeof(body), &info), MV_OK);
    CHECK_EQ(info.action, 0);
    CHECK_EQ(info.ndata, 8);
    CHECK_EQ(info.nbcn, 8);
    CHECK_EQ(info.data_rssi_last, -55);
    CHECK_EQ(info.data_nf_last, -95);
    CHECK_EQ(info.data_rssi_avg, -60);
    CHECK_EQ(info.data_nf_avg, -96);
    CHECK_EQ(info.bcn_rssi_last, -50);
    CHECK_EQ(info.bcn_nf_last, -96);
    CHECK_EQ(info.bcn_rssi_avg, -52);
    CHECK_EQ(info.bcn_nf_avg, -97);
    CHECK(info.tsf_bcn == 0x1122334455667788ull);

    /* The fixed fields are at the front; a trailing TLV is harmless. */
    CHECK_EQ(mv_rsp_rssi_info(body, MV_RSSI_INFO_RSP_LEN, &info), MV_OK);
    CHECK_EQ(info.tsf_bcn, 0x1122334455667788ull);
}

TEST_CASE(cmd_rsp_rssi_info_bad)
{
    uint8_t body[MV_RSSI_INFO_RSP_LEN];
    mv_rssi_info_t info;

    memset(body, 0, sizeof(body));
    CHECK_EQ(mv_rsp_rssi_info(NULL, 0, &info), MV_EINVAL);
    CHECK_EQ(mv_rsp_rssi_info(body, sizeof(body), NULL), MV_EINVAL);
    CHECK_EQ(mv_rsp_rssi_info(body, MV_RSSI_INFO_RSP_LEN - 1u, &info),
             MV_EBADMSG);
}

/* ---- 802_11_MAC_ADDRESS / MAC_MULTICAST_ADR --------------------------- */

TEST_CASE(cmd_mac_address)
{
    uint8_t buf[MV_CMD_MAC_ADDRESS_LEN + 8];
    uint8_t rsp[8];
    uint8_t mac[6];
    static const uint8_t addr[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_802_11_mac_address(buf, sizeof(buf), 0x0006u,
                                  MV_ACT_GEN_GET, NULL);
    CHECK_EQ(n, MV_CMD_MAC_ADDRESS_LEN);
    CHECK_EQ(mv_get_le16(buf), MV_CMD_802_11_MAC_ADDRESS);
    CHECK_EQ(mv_get_le16(buf + 2), MV_CMD_MAC_ADDRESS_LEN);
    CHECK_EQ(mv_get_le16(buf + 8), MV_ACT_GEN_GET);
    CHECK(unchanged_after(buf, MV_CMD_MAC_ADDRESS_LEN, sizeof(buf), 0xa5));

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_802_11_mac_address(buf, sizeof(buf), 0x0007u,
                                  MV_ACT_GEN_SET, addr);
    CHECK_EQ(n, MV_CMD_MAC_ADDRESS_LEN);
    CHECK_EQ(mv_get_le16(buf + 8), MV_ACT_GEN_SET);
    CHECK_MEM(buf + 10, addr, sizeof(addr));

    CHECK_EQ(mv_cmd_802_11_mac_address(buf, sizeof(buf), 1u,
                                       MV_ACT_GEN_SET, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_802_11_mac_address(buf, MV_CMD_MAC_ADDRESS_LEN - 1u, 1u,
                                       MV_ACT_GEN_GET, NULL),
             MV_ENOSPC);
    CHECK_EQ(mv_cmd_802_11_mac_address(NULL, 0, 1u, MV_ACT_GEN_GET, NULL),
             MV_EINVAL);

    /* Response body: action + echoed address. */
    memset(rsp, 0, sizeof(rsp));
    mv_put_le16(rsp, MV_ACT_GEN_GET);
    mv_memcpy(rsp + 2, addr, sizeof(addr));
    memset(mac, 0, sizeof(mac));
    CHECK_EQ(mv_rsp_802_11_mac_address(rsp, sizeof(rsp), mac), MV_OK);
    CHECK_MEM(mac, addr, sizeof(addr));
    CHECK_EQ(mv_rsp_802_11_mac_address(rsp, 7u, mac), MV_EBADMSG);
    CHECK_EQ(mv_rsp_802_11_mac_address(NULL, 0, mac), MV_EINVAL);
    CHECK_EQ(mv_rsp_802_11_mac_address(rsp, sizeof(rsp), NULL), MV_EINVAL);
}

TEST_CASE(cmd_mac_multicast)
{
    uint8_t buf[256];
    uint8_t macs[6 * 3] = {
        0x01, 0x00, 0x5e, 0x00, 0x00, 0x01,
        0x01, 0x00, 0x5e, 0x00, 0x00, 0x02,
        0x01, 0x00, 0x5e, 0x00, 0x00, 0x03
    };
    int n;

    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_mac_multicast_adr(buf, sizeof(buf), 0x0009u, MV_ACT_GEN_SET,
                                 macs, 3);
    CHECK_EQ(n, (int)(MV_CMD_MAC_MULTICAST_FIXED_LEN + 3u * 6u));
    CHECK_EQ(mv_get_le16(buf), MV_CMD_MAC_MULTICAST_ADR);
    CHECK_EQ(mv_get_le16(buf + 2), n);
    CHECK_EQ(mv_get_le16(buf + 8), MV_ACT_GEN_SET);
    CHECK_EQ(mv_get_le16(buf + 10), 3);
    CHECK_MEM(buf + MV_CMD_MAC_MULTICAST_FIXED_LEN, macs, sizeof(macs));
    CHECK(unchanged_after(buf, (size_t)n, sizeof(buf), 0xa5));

    /* An empty list is a valid "clear the filter" command. */
    memset(buf, 0xa5, sizeof(buf));
    n = mv_cmd_mac_multicast_adr(buf, sizeof(buf), 0x000au, MV_ACT_GEN_SET,
                                 NULL, 0);
    CHECK_EQ(n, (int)MV_CMD_MAC_MULTICAST_FIXED_LEN);
    CHECK_EQ(mv_get_le16(buf + 10), 0);

    CHECK_EQ(mv_cmd_mac_multicast_adr(buf, sizeof(buf), 1u, MV_ACT_GEN_SET,
                                      NULL, 1),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_mac_multicast_adr(buf, sizeof(buf), 1u, MV_ACT_GEN_SET,
                                      macs, MV_CMD_MAC_MULTICAST_MAX + 1u),
             MV_EINVAL);
    CHECK_EQ(mv_cmd_mac_multicast_adr(buf, 23u, 1u, MV_ACT_GEN_SET,
                                      macs, 2),
             MV_ENOSPC);
}
