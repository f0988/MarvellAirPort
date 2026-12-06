/*
 * MarvellAirPort - association command tests.
 *
 * The expected frame is written out in full: a byte-exact comparison is the
 * only way to catch an element emitted with the wrong length or at the wrong
 * offset, and the firmware silently mis-parses both.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>

#include "marvell/mv_assoc.h"
#include "mv_test.h"

static const uint8_t k_bssid[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
static const uint8_t k_rates[4] = { 0x82, 0x84, 0x8b, 0x96 };

static void fill_params(mv_assoc_params_t *p)
{
    memset(p, 0, sizeof(*p));
    memcpy(p->bssid, k_bssid, 6);
    memcpy(p->ssid, "Test", 4);
    p->ssid_len = 4;
    p->channel = 6;
    p->radio_type = 0;
    p->cap_info = 0x0431;
    p->listen_interval = 10;
    p->beacon_period = 100;
    p->dtim_period = 2;
    p->auth_type = MV_AUTH_OPEN_SYSTEM;
    p->rates = k_rates;
    p->rates_len = 4;
    p->wpa2 = 1;
}

/* 95 bytes: 8 header + 13 fixed + TLVs(SSID 8, DS 5, CF 12, rates 8,
 * auth 6, chan 11, RSN 24). */
static const uint8_t k_expected[95] = {
    /* host command header */
    0x12, 0x00, 0x5f, 0x00, 0x34, 0x12, 0x00, 0x00,
    /* peer, cap_info, listen, beacon, dtim */
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55,
    0x31, 0x04,
    0x0a, 0x00,
    0x64, 0x00,
    0x02,
    /* SSID */
    0x00, 0x00, 0x04, 0x00, 'T', 'e', 's', 't',
    /* DS parameters */
    0x03, 0x00, 0x01, 0x00, 0x06,
    /* CF parameters: eight zero bytes, as the reference emits them */
    0x04, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
    /* supported rates */
    0x01, 0x00, 0x04, 0x00, 0x82, 0x84, 0x8b, 0x96,
    /* auth type */
    0x1f, 0x01, 0x02, 0x00, 0x00, 0x00,
    /* channel list: channel 6, radio 0, unused bytes zero */
    0x01, 0x01, 0x07, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /* RSN: WPA2-PSK / CCMP */
    0x30, 0x00, 0x14, 0x00,
    0x01, 0x00,
    0x00, 0x0f, 0xac, 0x04,
    0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
    0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
    0x00, 0x00,
};

TEST_CASE(assoc_bytes)
{
    uint8_t buf[256];
    mv_assoc_params_t p;
    int n;

    fill_params(&p);
    n = mv_cmd_802_11_associate(buf, sizeof(buf), 0x1234, &p);
    CHECK_EQ(n, (int)sizeof(k_expected));
    CHECK_MEM(buf, k_expected, sizeof(k_expected));
    CHECK_EQ(mv_get_le16(buf + 2), (uint16_t)sizeof(k_expected));
}

TEST_CASE(assoc_without_rsn)
{
    uint8_t buf[256];
    mv_assoc_params_t p;
    int n;

    fill_params(&p);
    p.wpa2 = 0;
    n = mv_cmd_802_11_associate(buf, sizeof(buf), 0, &p);

    CHECK_EQ(n, (int)sizeof(k_expected) - (int)(4 + MV_ASSOC_RSN_IE_LEN));
    CHECK_EQ(mv_get_le16(buf + 2), (uint16_t)n);

    /* Everything after the header is the same frame, minus the RSN element
     * (the size field at offset 2 necessarily differs). */
    CHECK_MEM(buf + 8, k_expected + 8, (size_t)n - 8);
}

TEST_CASE(assoc_capinfo_masked)
{
    uint8_t buf[256];
    mv_assoc_params_t p;

    fill_params(&p);
    p.cap_info = 0xCFFF;   /* privacy + short slot + reserved bits set */
    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(buf), 0, &p),
             (int)sizeof(k_expected));
    CHECK_EQ(mv_get_le16(buf + 14), (uint16_t)(0xCFFF & MV_CAPINFO_MASK));
}

TEST_CASE(assoc_invalid)
{
    uint8_t buf[256];
    mv_assoc_params_t p;

    fill_params(&p);
    CHECK_EQ(mv_cmd_802_11_associate(NULL, sizeof(buf), 0, &p), MV_EINVAL);
    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(buf), 0, NULL), MV_EINVAL);

    p.ssid_len = 33;
    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(buf), 0, &p), MV_EINVAL);
    fill_params(&p);

    p.channel = 0;
    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(buf), 0, &p), MV_EINVAL);
    fill_params(&p);

    p.rates = NULL;
    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(buf), 0, &p), MV_EINVAL);
    fill_params(&p);

    p.rates_len = 0;
    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(buf), 0, &p), MV_EINVAL);
    fill_params(&p);

    p.rates_len = 33;
    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(buf), 0, &p), MV_EINVAL);
    fill_params(&p);

    p.auth_type = 7;
    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(buf), 0, &p), MV_EINVAL);
}

TEST_CASE(assoc_enospc)
{
    uint8_t buf[256];
    mv_assoc_params_t p;
    size_t i;

    fill_params(&p);
    memset(buf, 0x5a, sizeof(buf));

    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(k_expected) - 1, 0, &p),
             MV_ENOSPC);
    for (i = 0; i < sizeof(buf); i++) {
        if (buf[i] != 0x5a)
            break;
    }
    CHECK_EQ(i, sizeof(buf));   /* nothing written */

    CHECK_EQ(mv_cmd_802_11_associate(buf, sizeof(k_expected), 0, &p),
             (int)sizeof(k_expected));
}

TEST_CASE(deauth_bytes)
{
    static const uint8_t expected[16] = {
        0x24, 0x00, 0x10, 0x00, 0x34, 0x12, 0x00, 0x00,
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55,
        0x03, 0x00,
    };
    uint8_t buf[16];

    CHECK_EQ(mv_cmd_802_11_deauthenticate(buf, sizeof(buf), 0x1234, k_bssid, 3),
             16);
    CHECK_MEM(buf, expected, sizeof(expected));
    CHECK_EQ(mv_cmd_802_11_deauthenticate(buf, 15, 0, k_bssid, 3), MV_ENOSPC);
    CHECK_EQ(mv_cmd_802_11_deauthenticate(buf, sizeof(buf), 0, NULL, 3),
             MV_EINVAL);
}

TEST_CASE(assoc_rsp_ok)
{
    static const uint8_t body[11] = {
        0x31, 0x04,             /* capability */
        0x00, 0x00,             /* status: success */
        0xc1, 0x00,             /* aid 0x00c1 */
        0x01, 0x01, 0x82, 0x01, 0x00,   /* an element, contents irrelevant */
    };
    /* The same body with the two AID bits the firmware may set. */
    static const uint8_t body_aid_bits[7] = { 0x31, 0x04, 0x00, 0x00, 0xc1,
                                              0xc0, 0x00 };
    mv_assoc_rsp_t rsp;

    CHECK_EQ(mv_rsp_802_11_associate(body, sizeof(body), &rsp), MV_OK);
    CHECK_EQ(rsp.cap_info, 0x0431);
    CHECK_EQ(rsp.status_code, 0);
    CHECK_EQ(rsp.aid, 0x00c1);
    CHECK_EQ(rsp.ie_len, sizeof(body) - 6);
    CHECK_EQ(rsp.ie[0], 0x01);

    /* 0xc0c1 & 0x3fff == 0x00c1: the top two bits are not part of the AID. */
    CHECK_EQ(mv_rsp_802_11_associate(body_aid_bits, sizeof(body_aid_bits),
                                     &rsp),
             MV_OK);
    CHECK_EQ(rsp.aid, 0x00c1);
}

TEST_CASE(assoc_rsp_failure_status)
{
    static const uint8_t body[6] = { 0x31, 0x04, 0x11, 0x00, 0x00, 0x00 };
    mv_assoc_rsp_t rsp;

    CHECK_EQ(mv_rsp_802_11_associate(body, sizeof(body), &rsp), MV_OK);
    CHECK_EQ(rsp.status_code, 0x0011);
    CHECK_EQ(rsp.ie, NULL);
    CHECK_EQ(rsp.ie_len, 0);
}

TEST_CASE(assoc_rsp_malformed)
{
    static const uint8_t ok_no_ie[6] = { 0x31, 0x04, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t short_body[5] = { 0x31, 0x04, 0x00, 0x00, 0x00 };
    mv_assoc_rsp_t rsp;

    /* Success without IEs: the driver would not know the AP's rates. */
    CHECK_EQ(mv_rsp_802_11_associate(ok_no_ie, sizeof(ok_no_ie), &rsp),
             MV_EBADMSG);
    CHECK_EQ(mv_rsp_802_11_associate(short_body, sizeof(short_body), &rsp),
             MV_EBADMSG);
    CHECK_EQ(mv_rsp_802_11_associate(NULL, 6, &rsp), MV_EINVAL);
    CHECK_EQ(mv_rsp_802_11_associate(ok_no_ie, sizeof(ok_no_ie), NULL),
             MV_EINVAL);
}
