/*
 * MarvellAirPort - scan response and information element parsing tests.
 *
 * Every buffer is synthesised to the wire layout the firmware uses; the
 * offsets are spelled out next to the mwifiex line that defines them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_scan.h"
#include "marvell/mv_types.h"

/* Offsets inside one BSS description, counted from its beacon_size field.
 * scan.c:1795-1824: bssid[6], legacy RSSI byte, then
 * struct mwifiex_fixed_bcn_param (fw.h:1516: le64 tsf, le16 period,
 * le16 cap_info_bitmap), then the IEs. */
#define TEST_BCN_BSSID_OFF   0
#define TEST_BCN_RSSI_OFF    6
#define TEST_BCN_TSF_OFF     7
#define TEST_BCN_PERIOD_OFF  15
#define TEST_BCN_CAP_OFF     17
#define TEST_BCN_IE_OFF      MV_SCAN_BCN_HDR_LEN

/* Writes one BSS description at buf+off, returns the new offset. */
static size_t put_bss(uint8_t *buf, size_t off, const uint8_t *bssid,
                      uint8_t rssi_mag, uint16_t period, uint16_t cap,
                      const uint8_t *ies, size_t ie_len)
{
    uint8_t *p = buf + off;
    size_t bcn_size = MV_SCAN_BCN_HDR_LEN + ie_len;

    mv_put_le16(p, (uint16_t)bcn_size);
    memset(p + 2, 0, bcn_size);
    mv_memcpy(p + 2 + TEST_BCN_BSSID_OFF, bssid, 6);
    p[2 + TEST_BCN_RSSI_OFF] = rssi_mag;
    mv_put_le16(p + 2 + TEST_BCN_PERIOD_OFF, period);
    mv_put_le16(p + 2 + TEST_BCN_CAP_OFF, cap);
    if (ie_len)
        mv_memcpy(p + 2 + TEST_BCN_IE_OFF, ies, ie_len);
    return off + 2 + bcn_size;
}

/* Writes one information element (main.h:341: id, len, body). */
static size_t put_ie(uint8_t *buf, size_t off, uint8_t id,
                     const uint8_t *body, uint8_t len)
{
    buf[off] = id;
    buf[off + 1] = len;
    if (len)
        mv_memcpy(buf + off + 2, body, len);
    return off + 2 + len;
}

/* Writes the channel/band TLV (fw.h:167, 819-827): one {radio, channel}
 * pair per BSS. */
static size_t put_chan_band(uint8_t *buf, size_t off, const uint8_t *chans,
                            const uint8_t *radio, size_t n)
{
    uint8_t *p = buf + off;
    size_t i;

    mv_put_le16(p, MV_TLV_TYPE_CHANNELBANDLIST);
    mv_put_le16(p + 2, (uint16_t)(2u * n));
    for (i = 0; i < n; i++) {
        p[4 + 2 * i] = radio[i];
        p[5 + 2 * i] = chans[i];
    }
    return off + 4 + 2 * n;
}

/* Canonical two-BSS response: a 2.4 GHz WPA2 AP and a 5 GHz AP, plus the
 * channel/band TLV.  Returns the total response length. */
static size_t build_two_bss(uint8_t *buf)
{
    static const uint8_t ssid1[] = "MV-Test-24";
    static const uint8_t ssid2[] = "MV-Test-5G";
    static const uint8_t bssid1[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    static const uint8_t bssid2[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    static const uint8_t ds6[1] = {6};
    static const uint8_t ds149[1] = {149};
    static const uint8_t chan[2] = {6, 149};
    static const uint8_t radio[2] = {MV_RADIO_TYPE_BG, MV_RADIO_TYPE_A};
    /* version 1, group CCMP, 2 pairwise (CCMP, TKIP), 1 AKM (PSK),
     * capabilities 0x0080 = MFP required. */
    static const uint8_t rsn2p[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x02, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x00, 0x0f, 0xac, 0x02,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x02,
        0x80, 0x00,
    };
    static const uint8_t rsn1p[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x02,
        0x00, 0x00,
    };
    static const uint8_t htcap[26] = {0};
    uint8_t ies[160];
    size_t n;
    size_t off;

    n = put_ie(ies, 0, MV_IE_SSID, ssid1, (uint8_t)(sizeof(ssid1) - 1));
    n = put_ie(ies, n, MV_IE_DS_PARAMS, ds6, 1);
    n = put_ie(ies, n, MV_IE_RSN, rsn2p, (uint8_t)sizeof(rsn2p));
    n = put_ie(ies, n, MV_IE_HT_CAP, htcap, (uint8_t)sizeof(htcap));

    off = MV_SCAN_RSP_HDR_LEN;
    off = put_bss(buf, off, bssid1, 42, 100, 0x0411, ies, n);

    n = put_ie(ies, 0, MV_IE_SSID, ssid2, (uint8_t)(sizeof(ssid2) - 1));
    n = put_ie(ies, n, MV_IE_DS_PARAMS, ds149, 1);
    n = put_ie(ies, n, MV_IE_RSN, rsn1p, (uint8_t)sizeof(rsn1p));
    off = put_bss(buf, off, bssid2, 60, 200, 0x0011, ies, n);

    mv_put_le16(buf, (uint16_t)(off - MV_SCAN_RSP_HDR_LEN));
    buf[2] = 2;
    off = put_chan_band(buf, off, chan, radio, 2);
    return off;
}

TEST_CASE(scan_two_bss)
{
    static const uint8_t bssid1[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    static const uint8_t bssid2[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    uint8_t rsp[512];
    mv_bss_t bss[4];
    size_t len;
    size_t count = 99;
    const uint8_t *ie1;

    len = build_two_bss(rsp);
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 4, &count), MV_OK);
    CHECK_EQ(count, 2);

    CHECK_MEM(bss[0].bssid, bssid1, 6);
    CHECK_EQ(bss[0].ssid_len, 10);
    CHECK_MEM(bss[0].ssid, "MV-Test-24", 10);
    CHECK_EQ(bss[0].rssi, -42);
    CHECK_EQ(bss[0].channel, 6);
    CHECK_EQ(bss[0].band, MV_BAND_2GHZ);
    CHECK_EQ(bss[0].beacon_period, 100);
    CHECK_EQ(bss[0].cap_info, 0x0411);
    CHECK_EQ(bss[0].bss_type, 0);

    /* The IE pointer is borrowed from the caller's buffer. */
    ie1 = rsp + MV_SCAN_RSP_HDR_LEN + 2 + MV_SCAN_BCN_HDR_LEN;
    CHECK(bss[0].ie == ie1);
    /* SSID(12) + DS(3) + RSN(2+24) + HT(2+26). */
    CHECK_EQ(bss[0].ie_len, 12 + 3 + 26 + 28);

    CHECK_MEM(bss[1].bssid, bssid2, 6);
    CHECK_EQ(bss[1].ssid_len, 10);
    CHECK_MEM(bss[1].ssid, "MV-Test-5G", 10);
    CHECK_EQ(bss[1].rssi, -60);
    CHECK_EQ(bss[1].channel, 149);
    CHECK_EQ(bss[1].band, MV_BAND_5GHZ);
    CHECK_EQ(bss[1].beacon_period, 200);
    CHECK_EQ(bss[1].bss_type, 0);

    /* The RSN IE is reachable through the borrowed blob. */
    {
        const uint8_t *body = NULL;
        uint8_t body_len = 0;
        CHECK_EQ(mv_ie_find(bss[0].ie, bss[0].ie_len, MV_IE_RSN, NULL,
                            &body, &body_len), MV_OK);
        CHECK_EQ(body_len, 24);
        CHECK_EQ(mv_get_le16(body), 1);
        CHECK_EQ(mv_get_le16(body + 6), 2);   /* two pairwise suites */
    }
}

TEST_CASE(scan_over_capacity)
{
    uint8_t rsp[512];
    mv_bss_t bss[4];
    size_t len;
    size_t count = 99;

    len = build_two_bss(rsp);

    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 1, &count), MV_ENOSPC);
    CHECK_EQ(count, 1);
    CHECK_EQ(bss[0].channel, 6);

    count = 99;
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 0, &count), MV_ENOSPC);
    CHECK_EQ(count, 0);

    count = 99;
    CHECK_EQ(mv_scan_parse_response(rsp, len, NULL, 0, &count), MV_ENOSPC);
    CHECK_EQ(count, 0);

    /* Enough room is no longer an error. */
    count = 99;
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 2, &count), MV_OK);
    CHECK_EQ(count, 2);
}

TEST_CASE(scan_truncated_response)
{
    uint8_t rsp[512];
    mv_bss_t bss[4];
    size_t len;
    size_t count = 99;
    uint16_t desc_len;

    len = build_two_bss(rsp);
    desc_len = mv_get_le16(rsp);

    /* No response header at all. */
    CHECK_EQ(mv_scan_parse_response(rsp, 0, bss, 4, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);
    CHECK_EQ(mv_scan_parse_response(rsp, 2, bss, 4, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);
    CHECK_EQ(mv_scan_parse_response(NULL, 10, bss, 4, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);

    /* bss_descript_size larger than the body (scan.c:2170). */
    mv_put_le16(rsp, (uint16_t)(len - MV_SCAN_RSP_HDR_LEN + 1));
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 4, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);
    mv_put_le16(rsp, desc_len);

    /* number_of_sets above MWIFIEX_MAX_AP (scan.c:2143). */
    rsp[2] = MV_SCAN_MAX_AP + 1;
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 4, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);
    rsp[2] = 2;

    /* Zero beacon_size (scan.c:1772). */
    mv_put_le16(rsp + MV_SCAN_RSP_HDR_LEN, 0);
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 4, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);

    /* Beacon body shorter than bssid + rssi + fixed params (scan.c:1795). */
    mv_put_le16(rsp + MV_SCAN_RSP_HDR_LEN, MV_SCAN_BCN_HDR_LEN - 1);
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 4, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);

    /* A header-only response parses to zero entries: mwifiex's loop condition
     * includes bytes_left, so a promised set count is never an error by
     * itself (scan.c:2210). */
    memset(rsp, 0, sizeof(rsp));
    mv_put_le16(rsp, 0);
    rsp[2] = 1;
    count = 99;
    CHECK_EQ(mv_scan_parse_response(rsp, 3, bss, 4, &count), MV_OK);
    CHECK_EQ(count, 0);

    /* A second descriptor that starts with only one byte left. */
    memset(rsp, 0, sizeof(rsp));
    len = put_bss(rsp, MV_SCAN_RSP_HDR_LEN, (const uint8_t *)"AAAAAA", 30,
                  100, 0x0411, NULL, 0);
    mv_put_le16(rsp, (uint16_t)(len - MV_SCAN_RSP_HDR_LEN + 1));
    rsp[2] = 2;
    rsp[len] = 0x55;
    len += 1;
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 4, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);
}

TEST_CASE(scan_chan_band_tlv)
{
    uint8_t rsp[128];
    uint8_t ies[16];
    static const uint8_t ds8[1] = {8};
    static const uint8_t chan[1] = {8};
    static const uint8_t radio[1] = {MV_RADIO_TYPE_A};
    mv_bss_t bss[1];
    size_t n;
    size_t off;
    size_t count = 99;

    /* Channel 8 is a 2.4 GHz number, but the firmware says radio A: the TLV
     * wins (scan.c:2219-2226), just like mwifiex does with radio_type. */
    n = put_ie(ies, 0, MV_IE_DS_PARAMS, ds8, 1);
    off = put_bss(rsp, MV_SCAN_RSP_HDR_LEN, (const uint8_t *)"AAAAAA", 30,
                  100, 0x0411, ies, n);
    mv_put_le16(rsp, (uint16_t)(off - MV_SCAN_RSP_HDR_LEN));
    rsp[2] = 1;
    off = put_chan_band(rsp, off, chan, radio, 1);

    CHECK_EQ(mv_scan_parse_response(rsp, off, bss, 1, &count), MV_OK);
    CHECK_EQ(count, 1);
    CHECK_EQ(bss[0].channel, 8);
    CHECK_EQ(bss[0].band, MV_BAND_5GHZ);

    /* Without the TLV the same descriptor falls back to the channel number. */
    rsp[2] = 1;
    CHECK_EQ(mv_scan_parse_response(rsp, off - 6, bss, 1, &count), MV_OK);
    CHECK_EQ(count, 1);
    CHECK_EQ(bss[0].band, MV_BAND_2GHZ);
}

TEST_CASE(scan_hidden_ssid_and_ibss)
{
    uint8_t rsp[128];
    uint8_t ies[16];
    static const uint8_t ds1[1] = {1};
    mv_bss_t bss[1];
    size_t n;
    size_t off;
    size_t count = 99;

    /* No SSID IE at all: an empty, hidden SSID, not an error. */
    n = put_ie(ies, 0, MV_IE_DS_PARAMS, ds1, 1);
    off = put_bss(rsp, MV_SCAN_RSP_HDR_LEN, (const uint8_t *)"BBBBBB", 80,
                  50, 0x0002, ies, n);
    mv_put_le16(rsp, (uint16_t)(off - MV_SCAN_RSP_HDR_LEN));
    rsp[2] = 1;

    CHECK_EQ(mv_scan_parse_response(rsp, off, bss, 1, &count), MV_OK);
    CHECK_EQ(count, 1);
    CHECK_EQ(bss[0].ssid_len, 0);
    CHECK_EQ(bss[0].channel, 1);
    CHECK_EQ(bss[0].band, MV_BAND_2GHZ);
    /* capability bit 1 = IBSS (cfg80211.c:2243). */
    CHECK_EQ(bss[0].bss_type, 1);

    /* An empty SSID IE keeps the length at zero too. */
    n = put_ie(ies, 0, MV_IE_SSID, NULL, 0);
    n = put_ie(ies, n, MV_IE_DS_PARAMS, ds1, 1);
    off = put_bss(rsp, MV_SCAN_RSP_HDR_LEN, (const uint8_t *)"BBBBBB", 80,
                  50, 0x0001, ies, n);
    mv_put_le16(rsp, (uint16_t)(off - MV_SCAN_RSP_HDR_LEN));
    rsp[2] = 1;
    CHECK_EQ(mv_scan_parse_response(rsp, off, bss, 1, &count), MV_OK);
    CHECK_EQ(count, 1);
    CHECK_EQ(bss[0].ssid_len, 0);
    CHECK_EQ(bss[0].bss_type, 0);
}

TEST_CASE(scan_ie_iter)
{
    static const uint8_t ssid[] = "mv-ie";
    static const uint8_t wpa[] = {
        0x00, 0x50, 0xf2, 0x01, /* OUI + type 1 = WPA (scan.c:1353) */
        0x01, 0x00,             /* version */
        0x00, 0x50, 0xf2, 0x02, /* group TKIP */
        0x01, 0x00,             /* pairwise count */
        0x00, 0x50, 0xf2, 0x02,
        0x01, 0x00,             /* akm count */
        0x00, 0x50, 0xf2, 0x02,
    };
    static const uint8_t rsn[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x02,
        0x00, 0x00,
    };
    static const uint8_t ht[26] = {0};
    static const uint8_t oui[3] = {0x00, 0x50, 0xf2};
    static const uint8_t bad_oui[3] = {0x00, 0x50, 0xf3};
    static const uint8_t short_vendor[] = {0x00, 0x50};
    uint8_t ies[160];
    size_t len;
    size_t off = 0;
    uint8_t id = 0;
    const uint8_t *pl = NULL;
    uint8_t plen = 0;
    mv_rsn_t parsed;

    len = put_ie(ies, 0, MV_IE_SSID, ssid, (uint8_t)(sizeof(ssid) - 1));
    len = put_ie(ies, len, MV_IE_VENDOR, wpa, (uint8_t)sizeof(wpa));
    len = put_ie(ies, len, MV_IE_RSN, rsn, (uint8_t)sizeof(rsn));
    len = put_ie(ies, len, MV_IE_HT_CAP, ht, (uint8_t)sizeof(ht));

    CHECK_EQ(mv_ie_next(ies, len, &off, &id, &pl, &plen), MV_OK);
    CHECK_EQ(id, MV_IE_SSID);
    CHECK_EQ(plen, sizeof(ssid) - 1);
    CHECK(pl == ies + 2);

    CHECK_EQ(mv_ie_next(ies, len, &off, &id, &pl, &plen), MV_OK);
    CHECK_EQ(id, MV_IE_VENDOR);
    CHECK_EQ(plen, sizeof(wpa));
    CHECK_MEM(pl, wpa, sizeof(wpa));

    CHECK_EQ(mv_ie_next(ies, len, &off, &id, &pl, &plen), MV_OK);
    CHECK_EQ(id, MV_IE_RSN);
    CHECK_EQ(plen, sizeof(rsn));
    CHECK_EQ(mv_rsn_parse(pl, plen, &parsed), MV_OK);

    CHECK_EQ(mv_ie_next(ies, len, &off, &id, &pl, &plen), MV_OK);
    CHECK_EQ(id, MV_IE_HT_CAP);
    CHECK_EQ(plen, sizeof(ht));

    CHECK_EQ(mv_ie_next(ies, len, &off, &id, &pl, &plen), MV_EAGAIN);
    CHECK_EQ(off, len);

    /* mv_ie_find, with and without the vendor OUI. */
    pl = NULL;
    plen = 0;
    CHECK_EQ(mv_ie_find(ies, len, MV_IE_VENDOR, oui, &pl, &plen), MV_OK);
    CHECK_EQ(plen, sizeof(wpa));
    CHECK_MEM(pl, wpa, sizeof(wpa));
    CHECK_EQ(mv_ie_find(ies, len, MV_IE_VENDOR, bad_oui, &pl, &plen),
             MV_ENOTSUP);
    CHECK_EQ(mv_ie_find(ies, len, MV_IE_VENDOR, NULL, &pl, &plen), MV_OK);
    CHECK_EQ(mv_ie_find(ies, len, MV_IE_RSN, NULL, &pl, &plen), MV_OK);
    CHECK_EQ(plen, sizeof(rsn));
    CHECK_EQ(mv_ie_find(ies, len, 7, NULL, &pl, &plen), MV_ENOTSUP);
    CHECK_EQ(mv_ie_find(ies, 0, MV_IE_VENDOR, oui, &pl, &plen), MV_ENOTSUP);
    CHECK_EQ(mv_ie_find(NULL, 0, MV_IE_VENDOR, oui, &pl, &plen), MV_ENOTSUP);

    /* A vendor body shorter than the OUI can never match. */
    len = put_ie(ies, 0, MV_IE_VENDOR, short_vendor,
                 (uint8_t)sizeof(short_vendor));
    CHECK_EQ(mv_ie_find(ies, len, MV_IE_VENDOR, oui, &pl, &plen), MV_ENOTSUP);
}

TEST_CASE(scan_ie_malformed)
{
    uint8_t ies[64] = {0};
    uint8_t rsp[128];
    static const uint8_t ssid[] = "abc";
    mv_bss_t bss[1];
    size_t len;
    size_t off = 0;
    uint8_t id = 0;
    const uint8_t *pl = NULL;
    uint8_t plen = 0;
    size_t count = 99;

    /* Empty blob: clean end, not an error. */
    CHECK_EQ(mv_ie_next(ies, 0, &off, &id, &pl, &plen), MV_EAGAIN);

    /* Element length runs past the end of the blob (scan.c:1841). */
    ies[0] = MV_IE_SSID;
    ies[1] = 200;
    ies[2] = 'a';
    off = 0;
    CHECK_EQ(mv_ie_next(ies, 8, &off, &id, &pl, &plen), MV_EBADMSG);
    /* ...while an element ending exactly at the buffer end is fine. */
    ies[1] = 2;
    ies[3] = 'b';
    off = 0;
    CHECK_EQ(mv_ie_next(ies, 4, &off, &id, &pl, &plen), MV_OK);
    CHECK_EQ(plen, 2);
    CHECK_EQ(off, 4);

    /* One trailing byte is a truncated header. */
    ies[0] = 0;
    ies[1] = 1;
    ies[2] = 'x';
    ies[3] = MV_IE_HT_CAP;
    off = 0;
    CHECK_EQ(mv_ie_next(ies, 4, &off, &id, &pl, &plen), MV_OK);
    CHECK_EQ(off, 3);
    CHECK_EQ(mv_ie_next(ies, 4, &off, &id, &pl, &plen), MV_EBADMSG);

    /* A response whose only BSS has a corrupt element after the SSID fails
     * the whole parse: mwifiex returns -EFAULT from the same walk. */
    len = put_ie(ies, 0, MV_IE_SSID, ssid, (uint8_t)(sizeof(ssid) - 1));
    ies[len] = MV_IE_HT_CAP;
    ies[len + 1] = 0xf0;      /* promises 240 bytes, blob ends here */
    len += 2;
    len = put_bss(rsp, MV_SCAN_RSP_HDR_LEN, (const uint8_t *)"CCCCCC", 40,
                  100, 0x0411, ies, len);
    mv_put_le16(rsp, (uint16_t)(len - MV_SCAN_RSP_HDR_LEN));
    rsp[2] = 1;
    CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 1, &count), MV_EBADMSG);
    CHECK_EQ(count, 0);

    /* A 33-byte SSID is rejected (scan.c:1239). */
    {
        uint8_t big[33];
        memset(big, 'a', sizeof(big));
        len = put_ie(ies, 0, MV_IE_SSID, big, (uint8_t)sizeof(big));
        len = put_bss(rsp, MV_SCAN_RSP_HDR_LEN, (const uint8_t *)"CCCCCC",
                      40, 100, 0x0411, ies, len);
        mv_put_le16(rsp, (uint16_t)(len - MV_SCAN_RSP_HDR_LEN));
        rsp[2] = 1;
        CHECK_EQ(mv_scan_parse_response(rsp, len, bss, 1, &count),
                 MV_EBADMSG);
        CHECK_EQ(count, 0);
    }
}

TEST_CASE(scan_rsn_basic)
{
    static const uint8_t body[] = {
        0x01, 0x00,             /* version 1 */
        0x00, 0x0f, 0xac, 0x04, /* group CCMP */
        0x01, 0x00,             /* pairwise count 1 */
        0x00, 0x0f, 0xac, 0x04, /* pairwise CCMP */
        0x01, 0x00,             /* akm count 1 */
        0x00, 0x0f, 0xac, 0x02, /* PSK */
        0x80, 0x00,             /* MFP required */
    };
    static const uint8_t with_pmkid[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x02,
        0xc0, 0x00,             /* MFP required + capable */
        0x01, 0x00,             /* PMKID count 1 */
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xbb, 0xbb, 0xbb, 0xbb, 0xbb, 0xbb, 0xbb, 0xbb,
    };
    static const uint8_t no_caps[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x02,
    };
    mv_rsn_t rsn;

    CHECK_EQ(mv_rsn_parse(body, (uint8_t)sizeof(body), &rsn), MV_OK);
    CHECK_EQ(rsn.version, 1);
    CHECK_EQ(rsn.group_cipher, 0x000fac04u);
    CHECK_EQ(rsn.pairwise_count, 1);
    CHECK_EQ(rsn.pairwise[0], 0x000fac04u);
    CHECK_EQ(rsn.akm_count, 1);
    CHECK_EQ(rsn.akm[0], 0x000fac02u);
    CHECK_EQ(rsn.rsn_caps, MV_RSN_CAP_MFPR);
    CHECK(rsn.rsn_caps & MV_RSN_CAP_MFPR);
    CHECK(!(rsn.rsn_caps & MV_RSN_CAP_MFPC));
    CHECK_EQ(rsn.pmkid_count, 0);

    CHECK_EQ(mv_rsn_parse(with_pmkid, (uint8_t)sizeof(with_pmkid), &rsn),
             MV_OK);
    CHECK_EQ(rsn.rsn_caps, MV_RSN_CAP_MFPR | MV_RSN_CAP_MFPC);
    CHECK(rsn.rsn_caps & MV_RSN_CAP_MFPC);
    CHECK_EQ(rsn.pmkid_count, 1);

    /* Capabilities are optional. */
    CHECK_EQ(mv_rsn_parse(no_caps, (uint8_t)sizeof(no_caps), &rsn), MV_OK);
    CHECK_EQ(rsn.rsn_caps, 0);
    CHECK_EQ(rsn.pmkid_count, 0);
}

TEST_CASE(scan_rsn_truncated_and_unknown)
{
    static const uint8_t too_short[] = {
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01,
    };
    static const uint8_t short_pw[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x02, 0x00,             /* says 2 pairwise suites */
        0x00, 0x0f, 0xac, 0x04, /* but only one follows */
    };
    static const uint8_t many_akm[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x00, 0x00,             /* no pairwise suites */
        0x05, 0x00,             /* 5 AKM suites: more than mv_rsn_t holds */
    };
    static const uint8_t bad_pmkid[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x02,
        0x00, 0x00,             /* capabilities */
        0x01, 0x00,             /* claims one PMKID, none follows */
    };
    static const uint8_t unknown_akm[] = {
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x02, 0x00,
        0x00, 0x0f, 0xac, 0x02, /* PSK */
        0x00, 0x11, 0x22, 0x33, /* vendor AKM, kept verbatim */
        0x00, 0x00,
    };
    static const uint8_t wpa_body[] = {
        0x01, 0x00,
        0x00, 0x50, 0xf2, 0x02, /* WPA group TKIP */
        0x01, 0x00,
        0x00, 0x50, 0xf2, 0x02, /* WPA pairwise TKIP */
        0x01, 0x00,
        0x00, 0x50, 0xf2, 0x02, /* WPA PSK */
        0x00, 0x00,
    };
    mv_rsn_t rsn;

    /* Too short to hold even version+group+pairwise count. */
    CHECK_EQ(mv_rsn_parse(too_short, (uint8_t)sizeof(too_short), &rsn),
             MV_ENOTSUP);
    CHECK_EQ(mv_rsn_parse(too_short, 7, &rsn), MV_ENOTSUP);
    CHECK_EQ(mv_rsn_parse(NULL, 20, &rsn), MV_ENOTSUP);

    CHECK_EQ(mv_rsn_parse(short_pw, (uint8_t)sizeof(short_pw), &rsn),
             MV_ENOTSUP);
    CHECK_EQ(mv_rsn_parse(many_akm, (uint8_t)sizeof(many_akm), &rsn),
             MV_ENOTSUP);
    CHECK_EQ(mv_rsn_parse(bad_pmkid, (uint8_t)sizeof(bad_pmkid), &rsn),
             MV_ENOTSUP);

    CHECK_EQ(mv_rsn_parse(unknown_akm, (uint8_t)sizeof(unknown_akm), &rsn),
             MV_OK);
    CHECK_EQ(rsn.akm_count, 2);
    CHECK_EQ(rsn.akm[0], 0x000fac02u);
    CHECK_EQ(rsn.akm[1], 0x00112233u);

    /* The WPA element body has the same layout once the vendor header is
     * stripped (scan.c:1353-1380). */
    CHECK_EQ(mv_rsn_parse(wpa_body, (uint8_t)sizeof(wpa_body), &rsn), MV_OK);
    CHECK_EQ(rsn.group_cipher, 0x0050f202u);
    CHECK_EQ(rsn.pairwise[0], 0x0050f202u);
    CHECK_EQ(rsn.akm[0], 0x0050f202u);
    CHECK_EQ(rsn.rsn_caps, 0);
}

TEST_CASE(scan_chan_freq)
{
    uint8_t band = 0xff;
    unsigned ch;

    CHECK_EQ(mv_channel_to_freq(1, MV_BAND_2GHZ), 2412);
    CHECK_EQ(mv_channel_to_freq(6, MV_BAND_2GHZ), 2437);
    CHECK_EQ(mv_channel_to_freq(13, MV_BAND_2GHZ), 2472);
    CHECK_EQ(mv_channel_to_freq(14, MV_BAND_2GHZ), 2484);
    CHECK_EQ(mv_channel_to_freq(36, MV_BAND_5GHZ), 5180);
    CHECK_EQ(mv_channel_to_freq(149, MV_BAND_5GHZ), 5745);
    CHECK_EQ(mv_channel_to_freq(165, MV_BAND_5GHZ), 5825);
    CHECK_EQ(mv_channel_to_freq(0, MV_BAND_2GHZ), 0);
    CHECK_EQ(mv_channel_to_freq(0, MV_BAND_5GHZ), 0);
    CHECK_EQ(mv_channel_to_freq(15, MV_BAND_2GHZ), 0);

    CHECK_EQ(mv_freq_to_channel(2437, &band), 6);
    CHECK_EQ(band, MV_BAND_2GHZ);
    CHECK_EQ(mv_freq_to_channel(2484, &band), 14);
    CHECK_EQ(band, MV_BAND_2GHZ);
    CHECK_EQ(mv_freq_to_channel(2412, &band), 1);
    CHECK_EQ(mv_freq_to_channel(5180, &band), 36);
    CHECK_EQ(band, MV_BAND_5GHZ);
    CHECK_EQ(mv_freq_to_channel(5745, &band), 149);
    CHECK_EQ(band, MV_BAND_5GHZ);
    CHECK_EQ(mv_freq_to_channel(5825, &band), 165);

    /* cfg80211.c:1693-1695 carries 5040/5060/5080 as channels 8/12/16; the
     * 5 GHz mapping is simply (freq - 5000) / 5. */
    CHECK_EQ(mv_freq_to_channel(5040, &band), 8);
    CHECK_EQ(band, MV_BAND_5GHZ);

    /* Not centre frequencies: channel 0 and a zeroed band. */
    CHECK_EQ(mv_freq_to_channel(2400, &band), 0);
    CHECK_EQ(band, MV_BAND_2GHZ);
    CHECK_EQ(mv_freq_to_channel(5183, &band), 0);
    CHECK_EQ(mv_freq_to_channel(0, &band), 0);

    /* Round trips over the channel plan (cfg80211.c:1668-1724). */
    for (ch = 1; ch <= 13; ch++) {
        uint16_t freq = mv_channel_to_freq((uint8_t)ch, MV_BAND_2GHZ);
        CHECK_EQ(freq, 2407 + 5 * ch);
        CHECK_EQ(mv_freq_to_channel(freq, &band), ch);
        CHECK_EQ(band, MV_BAND_2GHZ);
    }
    for (ch = 36; ch <= 165; ch += 4) {
        uint16_t freq = mv_channel_to_freq((uint8_t)ch, MV_BAND_5GHZ);
        CHECK_EQ(freq, 5000 + 5 * ch);
        CHECK_EQ(mv_freq_to_channel(freq, &band), ch);
        CHECK_EQ(band, MV_BAND_5GHZ);
    }
}

TEST_CASE(scan_rssi_metric)
{
    CHECK_EQ(mv_rssi_to_metric(-120), 0);
    CHECK_EQ(mv_rssi_to_metric(-100), 0);
    CHECK_EQ(mv_rssi_to_metric(-99), 2);
    CHECK_EQ(mv_rssi_to_metric(-75), 50);
    CHECK_EQ(mv_rssi_to_metric(-51), 98);
    CHECK_EQ(mv_rssi_to_metric(-50), 100);
    CHECK_EQ(mv_rssi_to_metric(-30), 100);
    CHECK_EQ(mv_rssi_to_metric(0), 100);
}

/* Parses the same response at every truncation length.  Nothing may read
 * past the buffer and a failure may never leave entries behind. */
TEST_CASE(scan_truncation_loop)
{
    uint8_t rsp[512];
    mv_bss_t bss[4];
    size_t full;
    size_t n;

    full = build_two_bss(rsp);
    for (n = 0; n <= full; n++) {
        size_t count = 12345;
        mv_status_t st = mv_scan_parse_response(rsp, n, bss, 4, &count);

        CHECK(st == MV_OK || st == MV_EBADMSG || st == MV_ENOSPC);
        if (st == MV_EBADMSG)
            CHECK_EQ(count, 0);
        if (st == MV_OK) {
            size_t i;
            CHECK(count <= 2);
            for (i = 0; i < count; i++) {
                CHECK(bss[i].ie >= rsp);
                CHECK(bss[i].ie + bss[i].ie_len <= rsp + n);
            }
        }
        if (n == full) {
            CHECK_EQ(st, MV_OK);
            CHECK_EQ(count, 2);
        }
    }
}
