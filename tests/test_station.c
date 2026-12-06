/*
 * MarvellAirPort - tests for the station connection state machine.
 *
 * Every test drives the machine through a scripted fake mv_station_ops_t that
 * records the calls it receives (in order) and returns scripted statuses, so
 * ordering, failure handling and the retry policy are all observable without
 * hardware, threads or sleeping.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include <string.h>

#include "marvell/mv_crypto.h"
#include "marvell/mv_station.h"

/* ------------------------------------------------------------------ */
/* EAPOL frame construction (same offsets as tests/test_wpa.c)        */
/* ------------------------------------------------------------------ */

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_be64(uint8_t *p, uint64_t v)
{
    int i;

    for (i = 7; i >= 0; i--) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

static void hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
    size_t i;

    for (i = 0; i < out_len; i++) {
        unsigned hi = (unsigned)(hex[2 * i] <= '9' ? hex[2 * i] - '0'
                                                   : hex[2 * i] - 'a' + 10);
        unsigned lo = (unsigned)(hex[2 * i + 1] <= '9'
                                     ? hex[2 * i + 1] - '0'
                                     : hex[2 * i + 1] - 'a' + 10);

        out[i] = (uint8_t)((hi << 4) | lo);
    }
}

static int all_zero(const uint8_t *p, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++)
        if (p[i])
            return 0;
    return 1;
}

/* Builds an EAPOL-Key frame; returns its total length. */
static size_t build_frame(uint8_t *f, uint16_t key_info, uint16_t key_len,
                          uint64_t replay, const uint8_t nonce[32],
                          const uint8_t *kd, size_t kd_len)
{
    size_t total = 99 + kd_len;

    memset(f, 0, total);
    f[0] = 2;                                   /* EAPOL version 2        */
    f[1] = 3;                                   /* EAPOL-Key              */
    put_be16(f + 2, (uint16_t)(total - 4));
    f[4] = 2;                                   /* RSN key descriptor     */
    put_be16(f + 5, key_info);
    put_be16(f + 7, key_len);
    put_be64(f + 9, replay);
    if (nonce)
        memcpy(f + 17, nonce, 32);
    put_be16(f + 97, (uint16_t)kd_len);
    if (kd_len)
        memcpy(f + 99, kd, kd_len);
    return total;
}

static void set_mic(const uint8_t kck[16], uint8_t *frame, size_t len)
{
    uint8_t zero[16];
    uint8_t digest[20];
    mv_hmac_sha1_ctx hmac;

    memset(zero, 0, sizeof(zero));
    memset(frame + 81, 0, 16);
    mv_hmac_sha1_init(&hmac, kck, 16);
    mv_hmac_sha1_update(&hmac, frame, 81);
    mv_hmac_sha1_update(&hmac, zero, sizeof(zero));
    mv_hmac_sha1_update(&hmac, frame + 97, len - 97);
    mv_hmac_sha1_final(&hmac, digest);
    memcpy(frame + 81, digest, 16);
}

/* Message 1: version 2 | pairwise | ACK, no MIC (802.11-2016 12.7.6.2). */
static size_t build_m1(uint8_t *f, uint64_t replay,
                       const uint8_t anonce[32], const uint8_t *kd,
                       size_t kd_len)
{
    return build_frame(f, 0x008a, 16, replay, anonce, kd, kd_len);
}

/* GTK KDE: dd | len | 00:0f:ac | type | key id | reserved | gtk. */
static size_t build_gtk_kde(uint8_t *out, uint8_t key_id, const uint8_t *gtk,
                            size_t gtk_len, uint8_t type)
{
    out[0] = 0xdd;
    out[1] = (uint8_t)(4 + 2 + gtk_len);
    out[2] = 0x00;
    out[3] = 0x0f;
    out[4] = 0xac;
    out[5] = type;
    out[6] = (uint8_t)(key_id & 0x03);
    out[7] = 0x00;
    memcpy(out + 8, gtk, gtk_len);
    return 2 + 4 + 2 + gtk_len;
}

/* ------------------------------------------------------------------ */
/* scripted fake ops                                                  */
/* ------------------------------------------------------------------ */

#define TEST_MAX_TX  8
#define TEST_LOG_MAX 40

typedef struct {
    /* Scripted results; every op returns these unless noted. */
    mv_status_t scan_rc;
    mv_status_t assoc_rc;
    mv_status_t send_rc;
    mv_status_t ptk_rc;
    mv_status_t gtk_rc;
    mv_status_t link_rc;    /* applies to set_link(up); down always succeeds */
    mv_status_t disc_rc;

    uint32_t now;           /* ops.now_ms() value                          */
    uint8_t rng[MV_WPA_NONCE_LEN];  /* bytes handed out by get_random      */

    /* Call log, one letter per call: S can, A ssociate, E apol, P tk,
     * G tk, U p, D own, X disconnect. */
    char log[TEST_LOG_MAX];
    size_t log_len;

    int scan_calls;
    int assoc_calls;
    int send_calls;
    int ptk_calls;
    int gtk_calls;
    int link_calls;
    int disc_calls;
    int rng_calls;

    uint8_t scan_ssid[MV_STATION_MAX_SSID];
    uint8_t scan_ssid_len;
    const mv_bss_t *assoc_bss;
    mv_assoc_params_t assoc_params;

    uint8_t peer[6];
    uint8_t ptk[16];
    uint8_t ptk_len;
    uint8_t ptk_pn[8];
    uint8_t gtk_idx;
    uint8_t gtk[32];
    uint8_t gtk_len;
    uint8_t gtk_pn[8];

    bool link_up;
    mv_station_reason_t link_reason;
    mv_station_reason_t disc_reason;

    uint8_t tx[TEST_MAX_TX][MV_WPA_EAPOL_MAX];
    size_t tx_len[TEST_MAX_TX];
} fake_t;

static void fake_note(fake_t *f, char c)
{
    if (f->log_len + 1u < sizeof(f->log))
        f->log[f->log_len++] = c;
}

static mv_status_t f_scan(void *ctx, const uint8_t *ssid, uint8_t ssid_len)
{
    fake_t *f = (fake_t *)ctx;

    f->scan_calls++;
    fake_note(f, 'S');
    memcpy(f->scan_ssid, ssid, ssid_len);
    f->scan_ssid_len = ssid_len;
    return f->scan_rc;
}

static mv_status_t f_assoc(void *ctx, const mv_bss_t *bss,
                           const mv_assoc_params_t *params)
{
    fake_t *f = (fake_t *)ctx;

    f->assoc_calls++;
    fake_note(f, 'A');
    f->assoc_bss = bss;
    f->assoc_params = *params;
    return f->assoc_rc;
}

static mv_status_t f_send(void *ctx, const uint8_t *frame, size_t len)
{
    fake_t *f = (fake_t *)ctx;

    f->send_calls++;
    fake_note(f, 'E');
    if (f->send_calls <= TEST_MAX_TX &&
        len <= sizeof(f->tx[0])) {
        memcpy(f->tx[f->send_calls - 1], frame, len);
        f->tx_len[f->send_calls - 1] = len;
    }
    return f->send_rc;
}

static mv_status_t f_ptk(void *ctx, const uint8_t peer[6],
                         const uint8_t *key, uint8_t key_len,
                         const uint8_t pn[8])
{
    fake_t *f = (fake_t *)ctx;

    f->ptk_calls++;
    fake_note(f, 'P');
    memcpy(f->peer, peer, 6);
    memcpy(f->ptk, key, key_len);
    f->ptk_len = key_len;
    memcpy(f->ptk_pn, pn, 8);
    return f->ptk_rc;
}

static mv_status_t f_gtk(void *ctx, uint8_t key_idx, const uint8_t *key,
                         uint8_t key_len, const uint8_t pn[8])
{
    fake_t *f = (fake_t *)ctx;

    f->gtk_calls++;
    fake_note(f, 'G');
    f->gtk_idx = key_idx;
    memcpy(f->gtk, key, key_len);
    f->gtk_len = key_len;
    memcpy(f->gtk_pn, pn, 8);
    return f->gtk_rc;
}

static mv_status_t f_link(void *ctx, bool up, mv_station_reason_t reason)
{
    fake_t *f = (fake_t *)ctx;

    f->link_calls++;
    fake_note(f, up ? 'U' : 'D');
    f->link_up = up;
    f->link_reason = reason;
    return up ? f->link_rc : MV_OK;
}

static mv_status_t f_disc(void *ctx, mv_station_reason_t reason)
{
    fake_t *f = (fake_t *)ctx;

    f->disc_calls++;
    fake_note(f, 'X');
    f->disc_reason = reason;
    return f->disc_rc;
}

static uint32_t f_now(void *ctx)
{
    return ((fake_t *)ctx)->now;
}

static void f_random(void *ctx, uint8_t *out, size_t len)
{
    fake_t *f = (fake_t *)ctx;

    f->rng_calls++;
    memcpy(out, f->rng, len);
}

static void make_ops(mv_station_ops_t *ops)
{
    memset(ops, 0, sizeof(*ops));
    ops->scan = f_scan;
    ops->associate = f_assoc;
    ops->send_eapol = f_send;
    ops->install_ptk = f_ptk;
    ops->install_gtk = f_gtk;
    ops->set_link = f_link;
    ops->disconnect = f_disc;
    ops->now_ms = f_now;
    ops->get_random = f_random;
}

static void fake_init(fake_t *f)
{
    size_t i;

    memset(f, 0, sizeof(*f));
    f->scan_rc = MV_OK;
    f->assoc_rc = MV_OK;
    f->send_rc = MV_OK;
    f->ptk_rc = MV_OK;
    f->gtk_rc = MV_OK;
    f->link_rc = MV_OK;
    f->disc_rc = MV_OK;
    f->now = 1000u;
    /* Fixed SNonce: the fake AP derives the same PTK. */
    for (i = 0; i < sizeof(f->rng); i++)
        f->rng[i] = (uint8_t)(0x20u + i);
}

static int fake_log_is(const fake_t *f, const char *want)
{
    size_t len = strlen(want);

    return f->log_len == len && memcmp(f->log, want, len) == 0;
}

/* ------------------------------------------------------------------ */
/* scan entries and IEs                                               */
/* ------------------------------------------------------------------ */

static const uint8_t suite_ccmp[4] = { 0x00, 0x0f, 0xac, 0x04 };
static const uint8_t suite_tkip[4] = { 0x00, 0x0f, 0xac, 0x02 };
static const uint8_t akm_psk[4] = { 0x00, 0x0f, 0xac, 0x02 };
static const uint8_t akm_8021x[4] = { 0x00, 0x0f, 0xac, 0x01 };
static const uint8_t akm_sae[4] = { 0x00, 0x0f, 0xac, 0x08 };
static const uint8_t akm_psk_sha256[4] = { 0x00, 0x0f, 0xac, 0x06 };

static const uint8_t bssid_ap[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
static const uint8_t bssid_alt[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x66 };
static const uint8_t sta_mac[6] = { 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb };
static const uint8_t test_ssid[4] = { 'I', 'E', 'E', 'E' };
static const uint8_t test_pass[8] = { 'p', 'a', 's', 's', 'w', 'o',
                                      'r', 'd' };

/* RSN element body: version 1, one group cipher, one pairwise, one AKM.
 * Version, counts and capabilities are little-endian on the wire; the suites
 * are OUI||type read as big-endian (mv_rsn_parse(), scan.c:133-187). */
static uint8_t make_rsn(uint8_t *out, const uint8_t *group,
                        const uint8_t *pairwise, const uint8_t *akm,
                        uint16_t caps)
{
    out[0] = 0x01;
    out[1] = 0x00;
    memcpy(out + 2, group, 4);
    out[6] = 0x01;
    out[7] = 0x00;
    memcpy(out + 8, pairwise, 4);
    out[12] = 0x01;
    out[13] = 0x00;
    memcpy(out + 14, akm, 4);
    out[18] = (uint8_t)caps;
    out[19] = (uint8_t)(caps >> 8);
    return 20;
}

static size_t put_ie(uint8_t *out, uint8_t id, const uint8_t *body,
                     uint8_t len)
{
    out[0] = id;
    out[1] = len;
    if (len)
        memcpy(out + 2, body, len);
    return 2u + len;
}

/*
 * Builds the information elements of a scan entry: supported rates, then an
 * optional RSN element, then an optional WPA1 vendor element.
 */
static size_t make_ies(uint8_t *out, const uint8_t *rsn_body, uint8_t rsn_len,
                       int wpa1)
{
    static const uint8_t rates[4] = { 0x82, 0x84, 0x8b, 0x96 };
    static const uint8_t wpa1_ie[6] = { 0x00, 0x50, 0xf2, 0x01, 0x01, 0x00 };
    size_t off = 0;

    off += put_ie(out + off, MV_EID_SUPP_RATES, rates, sizeof(rates));
    if (rsn_body != NULL)
        off += put_ie(out + off, MV_IE_RSN, rsn_body, rsn_len);
    if (wpa1)
        off += put_ie(out + off, MV_IE_VENDOR, wpa1_ie, sizeof(wpa1_ie));
    return off;
}

static void make_bss(mv_bss_t *b, const uint8_t bssid[6],
                     const uint8_t *ssid, uint8_t ssid_len, int16_t rssi,
                     uint8_t channel, const uint8_t *ie, size_t ie_len)
{
    memset(b, 0, sizeof(*b));
    memcpy(b->bssid, bssid, 6);
    memcpy(b->ssid, ssid, ssid_len);
    b->ssid_len = ssid_len;
    b->rssi = rssi;
    b->channel = channel;
    b->band = MV_BAND_2GHZ;
    b->beacon_period = 100;
    b->cap_info = 0x0431;   /* ESS | privacy | short slot (test_assoc)     */
    b->bss_type = 0;
    b->ie = ie;
    b->ie_len = (uint16_t)ie_len;
}

/* ------------------------------------------------------------------ */
/* fixture                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    fake_t f;
    mv_station_t st;
    mv_bss_t bss;
    uint8_t ies[160];
    uint8_t anonce[32];
    uint8_t pmk[MV_WPA_PMK_LEN];
    uint8_t gtk[16];
    uint8_t rsn_ie[22];     /* the RSN IE echoed in message 1            */
    mv_wpa_keys_t ap;       /* the AP's copy of the PTK                  */
} env_t;

/*
 * Wires the machine to the fake ops and builds a default CCMP/PSK AP.  The
 * PMK and the AP's PTK are derived here the same way the station derives
 * them, so message 3 can carry a valid MIC.
 */
static void env_start(env_t *e)
{
    mv_station_ops_t ops;
    mv_station_cfg_t cfg;
    uint8_t rsn[20];

    memset(e, 0, sizeof(*e));
    fake_init(&e->f);
    hex_to_bytes("000102030405060708090a0b0c0d0e0f"
                 "101112131415161718191a1b1c1d1e1f", e->anonce, 32);
    hex_to_bytes("00112233445566778899aabbccddeeff", e->gtk, 16);

    make_rsn(rsn, suite_ccmp, suite_ccmp, akm_psk, 0);
    e->rsn_ie[0] = MV_IE_RSN;
    e->rsn_ie[1] = 20;
    memcpy(e->rsn_ie + 2, rsn, 20);

    make_bss(&e->bss, bssid_ap, test_ssid, sizeof(test_ssid), -40, 6,
             e->ies, make_ies(e->ies, rsn, sizeof(rsn), 0));

    CHECK_EQ(mv_wpa_pmk_from_passphrase(test_pass, sizeof(test_pass),
                                        test_ssid, sizeof(test_ssid),
                                        e->pmk), MV_OK);
    CHECK_EQ(mv_wpa_derive_ptk(e->pmk, bssid_ap, sta_mac, e->anonce,
                               e->f.rng, &e->ap), MV_OK);

    make_ops(&ops);
    memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = &e->f;
    memcpy(cfg.station_mac, sta_mac, 6);
    CHECK_EQ(mv_station_init(&e->st, &ops, &cfg), MV_OK);
    CHECK_EQ(e->st.state, MV_STATION_IDLE);
}

static void env_connect(env_t *e)
{
    CHECK_EQ(mv_station_connect(&e->st, test_ssid, sizeof(test_ssid),
                                test_pass, sizeof(test_pass), NULL), MV_OK);
    CHECK_EQ(e->st.state, MV_STATION_SCANNING);
    CHECK_EQ(e->f.scan_calls, 1);
    CHECK_EQ(e->f.scan_ssid_len, sizeof(test_ssid));
    CHECK_MEM(e->f.scan_ssid, test_ssid, sizeof(test_ssid));

    CHECK_EQ(mv_station_scan_done(&e->st, &e->bss, 1), MV_OK);
    CHECK_EQ(e->st.state, MV_STATION_ASSOCIATING);
    CHECK_EQ(e->f.assoc_calls, 1);
    CHECK_EQ(e->f.assoc_bss, &e->bss);

    CHECK_EQ(mv_station_assoc_result(&e->st, 0, 1), MV_OK);
    CHECK_EQ(e->st.state, MV_STATION_HANDSHAKING);
}

static size_t env_m1(env_t *e, uint8_t *f)
{
    return build_m1(f, 1, e->anonce, e->rsn_ie, sizeof(e->rsn_ie));
}

static size_t env_m3(env_t *e, uint8_t *f, int with_gtk, int corrupt_mic)
{
    uint8_t kd[64];
    size_t kd_len = 0;
    size_t len;

    if (with_gtk)
        kd_len = build_gtk_kde(kd, 1, e->gtk, sizeof(e->gtk), 1);
    /* 0x03ca: version 2 | pairwise | install | ACK | MIC | secure, key data
     * in the clear.  The encrypted-key-data bit (0x1000) must stay clear when
     * the GTK is not AES-wrapped; test_wpa's plaintext case does the same. */
    len = build_frame(f, 0x03ca, 16, 2, e->anonce, with_gtk ? kd : NULL,
                      kd_len);
    set_mic(e->ap.kck, f, len);
    if (corrupt_mic)
        f[95] ^= 0x01;   /* last MIC byte */
    return len;
}

/* Drives connect -> scan_done -> assoc_result -> M1 -> M3 to CONNECTED. */
static void env_connected(env_t *e)
{
    uint8_t f[256];
    size_t len;

    env_connect(e);
    len = env_m1(e, f);
    CHECK_EQ(mv_station_rx_eapol(&e->st, f, len), MV_OK);
    CHECK_EQ(e->f.send_calls, 1);
    len = env_m3(e, f, 1, 0);
    CHECK_EQ(mv_station_rx_eapol(&e->st, f, len), MV_OK);
    CHECK_EQ(e->st.state, MV_STATION_CONNECTED);
    CHECK_EQ(e->f.link_up, true);
}

/* ------------------------------------------------------------------ */
/* names and argument validation                                      */
/* ------------------------------------------------------------------ */

TEST_CASE(station_names)
{
    mv_station_t zero;
    int i;

    for (i = MV_STATION_IDLE; i <= MV_STATION_FAILED; i++) {
        const char *name = mv_station_state_name((mv_station_state_t)i);

        CHECK(name != NULL);
        CHECK(strcmp(name, "unknown") != 0);
    }
    for (i = MV_STATION_REASON_NONE; i <= MV_STATION_REASON_BAD_STATE; i++) {
        const char *name = mv_station_reason_name((mv_station_reason_t)i);

        CHECK(name != NULL);
        CHECK(strcmp(name, "unknown") != 0);
    }
    CHECK(strcmp(mv_station_state_name((mv_station_state_t)99), "unknown") ==
          0);
    CHECK(strcmp(mv_station_reason_name((mv_station_reason_t)99), "unknown") ==
          0);

    memset(&zero, 0, sizeof(zero));
    CHECK(strcmp(mv_station_last_error(&zero), "uninitialised") == 0);
    CHECK(strcmp(mv_station_last_error(NULL), "uninitialised") == 0);
}

TEST_CASE(station_invalid_init)
{
    mv_station_t st;
    mv_station_ops_t ops;
    mv_station_cfg_t cfg;

    make_ops(&ops);
    memset(&cfg, 0, sizeof(cfg));
    memcpy(cfg.station_mac, sta_mac, 6);

    CHECK_EQ(mv_station_init(NULL, &ops, &cfg), MV_EINVAL);
    CHECK_EQ(mv_station_init(&st, NULL, &cfg), MV_EINVAL);
    CHECK_EQ(mv_station_init(&st, &ops, NULL), MV_EINVAL);

    ops.get_random = NULL;
    CHECK_EQ(mv_station_init(&st, &ops, &cfg), MV_EINVAL);
    ops.get_random = f_random;
    ops.now_ms = NULL;
    CHECK_EQ(mv_station_init(&st, &ops, &cfg), MV_EINVAL);
    ops.now_ms = f_now;

    /* A multicast or all-zero station address is never valid. */
    cfg.station_mac[0] |= 0x01;
    CHECK_EQ(mv_station_init(&st, &ops, &cfg), MV_EINVAL);
    cfg.station_mac[0] = 0;
    memset(cfg.station_mac, 0, 6);
    CHECK_EQ(mv_station_init(&st, &ops, &cfg), MV_EINVAL);

    memcpy(cfg.station_mac, sta_mac, 6);
    CHECK_EQ(mv_station_init(&st, &ops, &cfg), MV_OK);
    CHECK_EQ(st.state, MV_STATION_IDLE);
}

TEST_CASE(station_invalid_connect)
{
    env_t e;
    uint8_t bad_bssid[6];

    env_start(&e);

    CHECK_EQ(mv_station_connect(&e.st, NULL, 4, test_pass, 8, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 0, test_pass, 8, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 33, test_pass, 8, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, NULL, 8, NULL),
             MV_EINVAL);
    /* 7 and 64 octet passphrases are not PSK passphrases (802.11 12.7.1.2). */
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 7, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 64, NULL),
             MV_EINVAL);
    memcpy(bad_bssid, bssid_ap, 6);
    bad_bssid[0] |= 0x01;
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, bad_bssid),
             MV_EINVAL);

    /* Nothing reached the driver, and a working link would survive this. */
    CHECK_EQ(e.f.scan_calls, 0);
    CHECK_EQ(e.st.state, MV_STATION_IDLE);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_NONE);
}

/* ------------------------------------------------------------------ */
/* the happy path                                                     */
/* ------------------------------------------------------------------ */

TEST_CASE(station_happy_path)
{
    env_t e;
    uint8_t f[256];
    size_t len;
    const mv_assoc_params_t *p;

    env_start(&e);
    env_connect(&e);

    p = &e.f.assoc_params;
    CHECK_MEM(p->bssid, bssid_ap, 6);
    CHECK_EQ(p->ssid_len, sizeof(test_ssid));
    CHECK_MEM(p->ssid, test_ssid, sizeof(test_ssid));
    CHECK_EQ(p->channel, 6);
    CHECK_EQ(p->radio_type, MV_RADIO_TYPE_BG);
    CHECK_EQ(p->cap_info, 0x0431 & MV_CAPINFO_MASK);
    CHECK_EQ(p->listen_interval, MV_STATION_LISTEN_INTERVAL);
    CHECK_EQ(p->beacon_period, 100);
    CHECK_EQ(p->dtim_period, 0);
    CHECK_EQ(p->auth_type, MV_AUTH_OPEN_SYSTEM);
    CHECK_EQ(p->wpa2, 1);
    CHECK_EQ(p->rates_len, 4);
    CHECK(p->rates != NULL);
    CHECK_MEM(p->rates, "\x82\x84\x8b\x96", 4);

    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_HANDSHAKING);
    CHECK_EQ(e.f.send_calls, 1);
    CHECK_EQ(e.st.stats.m2_sent, 1);
    CHECK_EQ(e.f.rng_calls, 1);

    /* The message 2 must carry our SNonce and the echoed RSN element. */
    CHECK_EQ(e.f.tx_len[0], 99 + sizeof(e.rsn_ie));
    CHECK_EQ(e.f.tx[0][0], 2);
    CHECK_EQ(e.f.tx[0][1], 3);
    CHECK_EQ(e.f.tx[0][5] << 8 | e.f.tx[0][6], 0x010a);
    CHECK_MEM(e.f.tx[0] + 17, e.f.rng, 32);
    CHECK_EQ(e.f.tx[0][97] << 8 | e.f.tx[0][98], (int)sizeof(e.rsn_ie));
    CHECK_MEM(e.f.tx[0] + 99, e.rsn_ie, sizeof(e.rsn_ie));

    len = env_m3(&e, f, 1, 0);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);

    /* Exact call order: scan, associate, M2, PTK, GTK, M4, link up. */
    CHECK(fake_log_is(&e.f, "SAEPGEU"));
    CHECK_EQ(e.st.state, MV_STATION_CONNECTED);

    /* Keys came from the handshake and were installed before M4. */
    CHECK_EQ(e.f.ptk_calls, 1);
    CHECK_EQ(e.f.ptk_len, 16);
    CHECK_MEM(e.f.ptk, e.ap.tk, 16);
    CHECK_MEM(e.f.peer, bssid_ap, 6);
    CHECK(all_zero(e.f.ptk_pn, 8));
    CHECK_EQ(e.f.gtk_calls, 1);
    CHECK_EQ(e.f.gtk_idx, 1);
    CHECK_EQ(e.f.gtk_len, 16);
    CHECK_MEM(e.f.gtk, e.gtk, 16);
    CHECK(all_zero(e.f.gtk_pn, 8));

    /* Link up is the last operation, and M4 was sent just before it. */
    CHECK_EQ(e.f.send_calls, 2);
    CHECK_EQ(e.f.link_calls, 1);
    CHECK_EQ(e.f.link_up, true);
    CHECK_EQ(e.f.link_reason, MV_STATION_REASON_CONNECTED);
    CHECK_EQ(e.f.disc_calls, 0);

    CHECK_EQ(e.st.stats.connects, 1);
    CHECK_EQ(e.st.stats.links, 1);
    CHECK_EQ(e.st.stats.handshakes, 1);
    CHECK_EQ(e.st.stats.retries, 0);
    CHECK_EQ(e.st.retries, 0);
    CHECK_EQ(e.st.aid, 1);
    CHECK(strcmp(mv_station_last_error(&e.st), "connected") == 0);

    /* A stale message 1 after the link is up must not restart anything. */
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_ESTATE);
    CHECK_EQ(e.st.state, MV_STATION_CONNECTED);
    CHECK_EQ(e.f.send_calls, 2);
}

TEST_CASE(station_out_of_order_eapol)
{
    env_t e;
    uint8_t f[256];
    size_t len;

    env_start(&e);
    env_connect(&e);

    /* Message 3 before message 1: ignored, not fatal (the AP resends). */
    len = env_m3(&e, f, 1, 0);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_ESTATE);
    CHECK_EQ(e.st.state, MV_STATION_HANDSHAKING);
    CHECK_EQ(e.st.stats.eapol_ignored, 1);
    CHECK_EQ(e.f.disc_calls, 0);
    CHECK_EQ(e.f.ptk_calls, 0);

    /* A retransmitted message 1 is answered again with the cached M2. */
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    CHECK_EQ(e.f.send_calls, 2);
    CHECK_EQ(e.st.stats.m2_sent, 2);

    /* And the handshake still completes. */
    len = env_m3(&e, f, 1, 0);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_CONNECTED);
}

/* ------------------------------------------------------------------ */
/* AP selection                                                       */
/* ------------------------------------------------------------------ */

TEST_CASE(station_no_ap)
{
    env_t e;

    env_start(&e);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, NULL, 0), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_NO_AP);
    CHECK_EQ(e.f.assoc_calls, 0);
    CHECK_EQ(e.f.disc_calls, 0);
    CHECK_EQ(e.st.stats.select_refusals, 1);
    CHECK_EQ(e.st.backoff_ms, MV_STATION_BACKOFF_INITIAL_MS);
    CHECK_EQ(e.st.deadline_ms, 1000u + MV_STATION_BACKOFF_INITIAL_MS);
    CHECK(strcmp(mv_station_last_error(&e.st), "no matching AP") == 0);

    /* The retry instant is driven by tick(), not by wall clock. */
    CHECK_EQ(mv_station_tick(&e.st, 2999u), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.f.scan_calls, 1);
    CHECK_EQ(mv_station_tick(&e.st, 3000u), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_SCANNING);
    CHECK_EQ(e.f.scan_calls, 2);
    CHECK_EQ(e.st.stats.retries, 1);
    CHECK_EQ(e.st.retries, 1);
}

TEST_CASE(station_bssid_pinned_mismatch)
{
    env_t e;

    env_start(&e);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8,
                                bssid_alt), MV_OK);
    /* The AP does not exist: refuse rather than fall back to another BSS. */
    CHECK_EQ(mv_station_scan_done(&e.st, &e.bss, 1), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_BSSID_MISMATCH);
    CHECK_EQ(e.f.assoc_calls, 0);
    CHECK(strcmp(mv_station_last_error(&e.st), "requested BSSID not usable") ==
          0);
}

TEST_CASE(station_select_strongest_rssi)
{
    env_t e;
    mv_bss_t list[2];
    uint8_t ies_a[64];
    uint8_t ies_b[64];
    uint8_t rsn[20];

    env_start(&e);
    make_rsn(rsn, suite_ccmp, suite_ccmp, akm_psk, 0);
    /* Weaker AP first: selection must not follow list order. */
    make_bss(&list[0], bssid_ap, test_ssid, 4, -75, 6, ies_a,
             make_ies(ies_a, rsn, sizeof(rsn), 0));
    make_bss(&list[1], bssid_alt, test_ssid, 4, -45, 11, ies_b,
             make_ies(ies_b, rsn, sizeof(rsn), 0));

    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, list, 2), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_ASSOCIATING);
    CHECK_EQ(e.f.assoc_calls, 1);
    CHECK_MEM(e.f.assoc_params.bssid, bssid_alt, 6);
    CHECK_EQ(e.f.assoc_params.channel, 11);
}

TEST_CASE(station_bssid_override)
{
    env_t e;
    mv_bss_t list[2];
    uint8_t ies_a[64];
    uint8_t ies_b[64];
    uint8_t rsn[20];

    env_start(&e);
    make_rsn(rsn, suite_ccmp, suite_ccmp, akm_psk, 0);
    make_bss(&list[0], bssid_alt, test_ssid, 4, -40, 11, ies_a,
             make_ies(ies_a, rsn, sizeof(rsn), 0));
    make_bss(&list[1], bssid_ap, test_ssid, 4, -80, 6, ies_b,
             make_ies(ies_b, rsn, sizeof(rsn), 0));

    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, bssid_ap),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, list, 2), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_ASSOCIATING);
    /* The pinned BSSID wins even though the other AP is 40 dB stronger. */
    CHECK_MEM(e.f.assoc_params.bssid, bssid_ap, 6);
    CHECK_EQ(e.f.assoc_params.channel, 6);
}

TEST_CASE(station_hidden_ssid)
{
    env_t e;
    mv_bss_t hidden;
    static const uint8_t no_ssid[1] = { 0 };
    uint8_t rsn[20];
    uint8_t ies[64];

    env_start(&e);
    make_rsn(rsn, suite_ccmp, suite_ccmp, akm_psk, 0);
    make_bss(&hidden, bssid_ap, no_ssid, 0, -40, 6, ies,
             make_ies(ies, rsn, sizeof(rsn), 0));

    /* Without a pinned BSSID a hidden AP cannot be identified. */
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, &hidden, 1), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_NO_AP);

    /* With the BSSID pinned the requested SSID is used for association. */
    env_start(&e);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, bssid_ap),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, &hidden, 1), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_ASSOCIATING);
    CHECK_EQ(e.f.assoc_calls, 1);
    CHECK_MEM(e.f.assoc_params.bssid, bssid_ap, 6);
    CHECK_EQ(e.f.assoc_params.ssid_len, 4);
    CHECK_MEM(e.f.assoc_params.ssid, test_ssid, 4);
}

/* ------------------------------------------------------------------ */
/* refusals                                                           */
/* ------------------------------------------------------------------ */

static void expect_refusal(env_t *e, const uint8_t *ie, size_t ie_len,
                           mv_station_reason_t want)
{
    make_bss(&e->bss, bssid_ap, test_ssid, 4, -40, 6, ie, ie_len);
    CHECK_EQ(mv_station_connect(&e->st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e->st, &e->bss, 1), MV_OK);
    CHECK_EQ(e->st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e->st.last_reason, want);
    CHECK_EQ(e->f.assoc_calls, 0);
    CHECK_EQ(e->f.disc_calls, 0);
    CHECK_EQ(e->st.stats.select_refusals, 1);
    CHECK(strcmp(mv_station_last_error(&e->st),
                 mv_station_reason_name(want)) == 0);
}

TEST_CASE(station_refuse_open)
{
    env_t e;
    uint8_t ies[64];

    env_start(&e);
    expect_refusal(&e, ies, make_ies(ies, NULL, 0, 0),
                   MV_STATION_REASON_OPEN_NETWORK);
}

TEST_CASE(station_refuse_wpa1)
{
    env_t e;
    uint8_t ies[64];

    env_start(&e);
    expect_refusal(&e, ies, make_ies(ies, NULL, 0, 1),
                   MV_STATION_REASON_WPA1_ONLY);
}

TEST_CASE(station_refuse_wpa3)
{
    env_t e;
    uint8_t ies[128];
    uint8_t rsn[20];

    env_start(&e);
    make_rsn(rsn, suite_ccmp, suite_ccmp, akm_sae, 0);
    expect_refusal(&e, ies, make_ies(ies, rsn, sizeof(rsn), 0),
                   MV_STATION_REASON_SAE_ONLY);
}

TEST_CASE(station_refuse_tkip)
{
    env_t e;
    uint8_t ies[128];
    uint8_t rsn[20];

    env_start(&e);
    make_rsn(rsn, suite_tkip, suite_tkip, akm_psk, 0);
    expect_refusal(&e, ies, make_ies(ies, rsn, sizeof(rsn), 0),
                   MV_STATION_REASON_TKIP_ONLY);
}

TEST_CASE(station_refuse_enterprise)
{
    env_t e;
    uint8_t ies[128];
    uint8_t rsn[20];

    env_start(&e);
    make_rsn(rsn, suite_ccmp, suite_ccmp, akm_8021x, 0);
    expect_refusal(&e, ies, make_ies(ies, rsn, sizeof(rsn), 0),
                   MV_STATION_REASON_ENTERPRISE);
}

TEST_CASE(station_refuse_psk_sha256)
{
    env_t e;
    uint8_t ies[128];
    uint8_t rsn[20];

    env_start(&e);
    /* PSK-SHA256 alone changes the KDF mv_wpa does not implement. */
    make_rsn(rsn, suite_ccmp, suite_ccmp, akm_psk_sha256, 0);
    expect_refusal(&e, ies, make_ies(ies, rsn, sizeof(rsn), 0),
                   MV_STATION_REASON_AKM_UNSUPPORTED);
}

TEST_CASE(station_refuse_mfp_required)
{
    env_t e;
    uint8_t ies[128];
    uint8_t rsn[20];

    env_start(&e);
    make_rsn(rsn, suite_ccmp, suite_ccmp, akm_psk, MV_RSN_CAP_MFPR);
    expect_refusal(&e, ies, make_ies(ies, rsn, sizeof(rsn), 0),
                   MV_STATION_REASON_MFP_REQUIRED);
}

TEST_CASE(station_refuse_group_tkip)
{
    env_t e;
    uint8_t ies[128];
    uint8_t rsn[20];

    env_start(&e);
    /* CCMP pairwise but a TKIP group key: GTK installation is CCMP-only. */
    make_rsn(rsn, suite_tkip, suite_ccmp, akm_psk, 0);
    expect_refusal(&e, ies, make_ies(ies, rsn, sizeof(rsn), 0),
                   MV_STATION_REASON_GROUP_CIPHER);
}

TEST_CASE(station_skips_unusable_ap)
{
    env_t e;
    mv_bss_t list[2];
    uint8_t ies_weak[128];
    uint8_t ies_good[128];
    uint8_t rsn_tkip[20];
    uint8_t rsn_ccmp[20];

    env_start(&e);
    make_rsn(rsn_tkip, suite_tkip, suite_tkip, akm_psk, 0);
    make_rsn(rsn_ccmp, suite_ccmp, suite_ccmp, akm_psk, 0);
    /* The stronger AP is TKIP-only; the CCMP one must still be joined. */
    make_bss(&list[0], bssid_alt, test_ssid, 4, -30, 11, ies_weak,
             make_ies(ies_weak, rsn_tkip, sizeof(rsn_tkip), 0));
    make_bss(&list[1], bssid_ap, test_ssid, 4, -70, 6, ies_good,
             make_ies(ies_good, rsn_ccmp, sizeof(rsn_ccmp), 0));

    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, list, 2), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_ASSOCIATING);
    CHECK_MEM(e.f.assoc_params.bssid, bssid_ap, 6);
    (void)ies_weak;
}

/* ------------------------------------------------------------------ */
/* association retry and backoff                                      */
/* ------------------------------------------------------------------ */

TEST_CASE(station_assoc_rejected_retry)
{
    env_t e;
    uint8_t f[256];
    size_t len;

    env_start(&e);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, &e.bss, 1), MV_OK);
    /* Status 17: "try again later". A rejection is a retryable failure. */
    CHECK_EQ(mv_station_assoc_result(&e.st, 17, 0), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_ASSOC_REJECTED);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.f.disc_reason, MV_STATION_REASON_ASSOC_REJECTED);
    CHECK_EQ(e.st.stats.assoc_rejects, 1);
    CHECK_EQ(e.st.retries, 1);
    CHECK_EQ(e.st.backoff_ms, MV_STATION_BACKOFF_INITIAL_MS);

    /* Wait out the backoff, retry, and complete this time. */
    CHECK_EQ(mv_station_tick(&e.st, 3000u), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_SCANNING);
    CHECK_EQ(e.f.scan_calls, 2);
    CHECK_EQ(mv_station_scan_done(&e.st, &e.bss, 1), MV_OK);
    CHECK_EQ(e.f.assoc_calls, 2);
    CHECK_EQ(mv_station_assoc_result(&e.st, 0, 1), MV_OK);
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    len = env_m3(&e, f, 1, 0);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_CONNECTED);
    /* Success resets the retry budget. */
    CHECK_EQ(e.st.retries, 0);
    CHECK_EQ(e.st.backoff_ms, 0);
    CHECK_EQ(e.st.stats.links, 1);
}

TEST_CASE(station_backoff_exhaustion)
{
    env_t e;
    uint32_t want[6] = { 2000u, 4000u, 8000u, 16000u, 32000u, 60000u };
    int i;

    env_start(&e);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, NULL, 0), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);

    for (i = 0; i < 5; i++) {
        CHECK_EQ(e.st.backoff_ms, want[i]);
        /* tick exactly at the deadline issues the retry scan */
        CHECK_EQ(mv_station_tick(&e.st, e.st.deadline_ms), MV_OK);
        CHECK_EQ(e.st.state, MV_STATION_SCANNING);
        CHECK_EQ(e.st.retries, (uint32_t)(i + 1));
        /* fail the retry with an empty scan list */
        CHECK_EQ(mv_station_scan_done(&e.st, NULL, 0), MV_OK);
        CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
        CHECK_EQ(e.st.backoff_ms, want[i + 1]);
    }

    /* The seventh consecutive failure parks the machine. */
    CHECK_EQ(e.st.retries, MV_STATION_MAX_RETRIES);
    CHECK_EQ(e.st.backoff_ms, MV_STATION_BACKOFF_MAX_MS);
    CHECK_EQ(mv_station_tick(&e.st, e.st.deadline_ms), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_SCANNING);
    CHECK_EQ(mv_station_scan_done(&e.st, NULL, 0), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_FAILED);
    CHECK_EQ(e.st.stats.failures, 7);
    CHECK_EQ(e.f.scan_calls, 7);
    CHECK(strcmp(mv_station_last_error(&e.st), "no matching AP") == 0);

    /* A fresh connect() from FAILED is allowed and starts a new budget. */
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_SCANNING);
    CHECK_EQ(e.st.retries, 0);
    CHECK_EQ(e.f.scan_calls, 8);
}

TEST_CASE(station_scan_op_failure)
{
    env_t e;

    env_start(&e);
    e.f.scan_rc = MV_ENODEV;
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_ENODEV);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_SCAN_FAILED);
    CHECK_EQ(e.f.scan_calls, 1);
    CHECK_EQ(e.st.stats.op_failures, 1);
}

TEST_CASE(station_assoc_op_failure)
{
    env_t e;

    env_start(&e);
    e.f.assoc_rc = MV_EIO;
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, &e.bss, 1), MV_EIO);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_ASSOC_FAILED);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.stats.assoc_errors, 1);
}

TEST_CASE(station_assoc_late_event)
{
    env_t e;

    env_start(&e);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    /* The result of an earlier attempt must not be applied in IDLE. */
    CHECK_EQ(mv_station_assoc_result(&e.st, 0, 1), MV_ESTATE);
    CHECK_EQ(e.st.state, MV_STATION_SCANNING);
    CHECK_EQ(e.st.stats.assoc_late, 1);

    CHECK_EQ(mv_station_scan_done(&e.st, &e.bss, 1), MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, &e.bss, 1), MV_ESTATE);
    CHECK_EQ(e.st.stats.scan_late, 1);
    CHECK_EQ(e.f.assoc_calls, 1);
}

/* ------------------------------------------------------------------ */
/* handshake failures                                                 */
/* ------------------------------------------------------------------ */

TEST_CASE(station_handshake_timeout)
{
    env_t e;

    env_start(&e);
    env_connect(&e);
    CHECK_EQ(e.st.deadline_ms, 1000u + MV_STATION_HANDSHAKE_TIMEOUT_MS);

    CHECK_EQ(mv_station_tick(&e.st, 1000u + MV_STATION_HANDSHAKE_TIMEOUT_MS -
                                         1u), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_HANDSHAKING);
    CHECK_EQ(mv_station_tick(&e.st, 1000u + MV_STATION_HANDSHAKE_TIMEOUT_MS),
             MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_HANDSHAKE_TIMEOUT);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.stats.timeouts, 1);
    CHECK_EQ(e.st.wpa.state, MV_WPA_IDLE);
}

TEST_CASE(station_mic_failure)
{
    env_t e;
    uint8_t f[256];
    size_t len;

    env_start(&e);
    env_connect(&e);
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);

    /* Message 3 with a corrupted MIC: fatal, not a stuck handshake. */
    len = env_m3(&e, f, 1, 1);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_EBADMSG);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_HANDSHAKE_FAILED);
    CHECK_EQ(e.st.stats.handshake_errors, 1);
    CHECK_EQ(e.f.ptk_calls, 0);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.f.disc_reason, MV_STATION_REASON_HANDSHAKE_FAILED);
    CHECK_EQ(e.f.link_calls, 0);
    CHECK_EQ(e.st.stats.links, 0);
    CHECK_EQ(e.st.wpa.state, MV_WPA_IDLE);
}

TEST_CASE(station_send_eapol_failure)
{
    env_t e;
    uint8_t f[256];
    size_t len;

    env_start(&e);
    env_connect(&e);
    e.f.send_rc = MV_EIO;   /* the M2 cannot reach the AP */
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_EIO);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_TX_FAILED);
    CHECK_EQ(e.st.stats.tx_failures, 1);
    CHECK_EQ(e.f.send_calls, 1);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.f.link_calls, 0);
}

TEST_CASE(station_install_ptk_failure)
{
    env_t e;
    uint8_t f[256];
    size_t len;

    env_start(&e);
    env_connect(&e);
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    e.f.ptk_rc = MV_ENODEV;

    len = env_m3(&e, f, 1, 0);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_ENODEV);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_KEY_INSTALL_FAILED);
    CHECK_EQ(e.f.ptk_calls, 1);
    CHECK_EQ(e.f.gtk_calls, 0);      /* never install a group key after this */
    CHECK_EQ(e.f.send_calls, 1);     /* no message 4                          */
    CHECK_EQ(e.f.link_calls, 0);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.stats.key_failures, 1);
}

TEST_CASE(station_install_gtk_failure)
{
    env_t e;
    uint8_t f[256];
    size_t len;

    env_start(&e);
    env_connect(&e);
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    e.f.gtk_rc = MV_ENOSPC;

    len = env_m3(&e, f, 1, 0);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_ENOSPC);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_KEY_INSTALL_FAILED);
    CHECK_EQ(e.f.ptk_calls, 1);
    CHECK_EQ(e.f.gtk_calls, 1);
    CHECK_EQ(e.f.send_calls, 1);     /* no message 4                          */
    CHECK_EQ(e.f.link_calls, 0);
    CHECK_EQ(e.f.disc_calls, 1);
}

TEST_CASE(station_gtk_absent)
{
    env_t e;
    uint8_t f[256];
    size_t len;

    env_start(&e);
    env_connect(&e);
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);

    /* No GTK in message 3: the PTK alone is enough to bring the link up. */
    len = env_m3(&e, f, 0, 0);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_CONNECTED);
    CHECK_EQ(e.f.ptk_calls, 1);
    CHECK_EQ(e.f.gtk_calls, 0);
    CHECK_EQ(e.f.link_calls, 1);
    CHECK_EQ(e.f.link_up, true);
}

TEST_CASE(station_link_up_failure)
{
    env_t e;
    uint8_t f[256];
    size_t len;

    env_start(&e);
    env_connect(&e);
    len = env_m1(&e, f);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_OK);
    e.f.link_rc = MV_ETIMEDOUT;

    len = env_m3(&e, f, 1, 0);
    CHECK_EQ(mv_station_rx_eapol(&e.st, f, len), MV_ETIMEDOUT);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_LINK_FAILED);
    /* The caller is told to bring the link up exactly once; the op contract
     * says a failing set_link(up) leaves the link down by itself. */
    CHECK_EQ(e.f.link_calls, 1);
    CHECK_EQ(e.st.link_up, false);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.stats.link_up_failures, 1);
    CHECK_EQ(e.st.stats.links, 0);
}

/* ------------------------------------------------------------------ */
/* link loss, disconnect, reset                                       */
/* ------------------------------------------------------------------ */

TEST_CASE(station_link_lost_reconnect)
{
    env_t e;

    env_start(&e);
    env_connected(&e);
    CHECK_EQ(e.f.disc_calls, 0);

    CHECK_EQ(mv_station_link_lost(&e.st, MV_STATION_REASON_LINK_LOST), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_LINK_LOST);
    CHECK_EQ(e.f.link_up, false);
    CHECK_EQ(e.f.link_reason, MV_STATION_REASON_LINK_LOST);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.link_up, false);
    CHECK_EQ(e.st.stats.link_losts, 1);

    /* Backoff, then a new scan attempt without a new connect(). */
    CHECK_EQ(mv_station_tick(&e.st, 3000u), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_SCANNING);
    CHECK_EQ(e.f.scan_calls, 2);
    CHECK_EQ(e.st.retries, 1);

    /* Losing a link that is already down is not an error to act on. */
    CHECK_EQ(mv_station_link_lost(&e.st, MV_STATION_REASON_LINK_LOST),
             MV_ESTATE);
    CHECK_EQ(e.st.stats.link_lost_ignored, 1);
}

TEST_CASE(station_link_lost_during_handshake)
{
    env_t e;

    env_start(&e);
    env_connect(&e);
    CHECK_EQ(mv_station_link_lost(&e.st, MV_STATION_REASON_LINK_LOST), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    /* Nothing was up yet, so only the deauthenticate is issued. */
    CHECK_EQ(e.f.link_calls, 0);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.stats.link_losts, 1);
}

TEST_CASE(station_disconnect_states)
{
    env_t e;

    /* From SCANNING: no associate was issued, so no deauthenticate either. */
    env_start(&e);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_disconnect(&e.st, MV_STATION_REASON_USER), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_IDLE);
    CHECK_EQ(e.f.disc_calls, 0);
    CHECK_EQ(e.f.link_calls, 0);
    CHECK_EQ(e.st.stats.disconnects, 1);

    /* From HANDSHAKING: the AP context exists, so it is torn down. */
    env_start(&e);
    env_connect(&e);
    CHECK_EQ(mv_station_disconnect(&e.st, MV_STATION_REASON_USER), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_IDLE);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.f.link_calls, 0);
    CHECK_EQ(e.st.wpa.state, MV_WPA_IDLE);

    /* From CONNECTED: link down first, then deauthenticate. */
    env_start(&e);
    env_connected(&e);
    CHECK_EQ(mv_station_disconnect(&e.st, MV_STATION_REASON_USER), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_IDLE);
    CHECK_EQ(e.f.link_calls, 2);   /* up from the handshake, down on teardown */
    CHECK_EQ(e.f.link_up, false);
    CHECK_EQ(e.f.link_reason, MV_STATION_REASON_USER);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.retries, 0);

    /* From BACKOFF: nothing to tear down, budget cleared. */
    env_start(&e);
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(mv_station_scan_done(&e.st, NULL, 0), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_BACKOFF);
    CHECK_EQ(mv_station_disconnect(&e.st, MV_STATION_REASON_USER), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_IDLE);
    CHECK_EQ(e.st.retries, 0);
    CHECK_EQ(e.f.scan_calls, 1);

    /* From IDLE: a no-op that still records the reason. */
    CHECK_EQ(mv_station_disconnect(&e.st, MV_STATION_REASON_USER), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_IDLE);
}

TEST_CASE(station_reset_from_connected)
{
    env_t e;

    env_start(&e);
    env_connected(&e);
    CHECK_EQ(e.st.stats.links, 1);

    CHECK_EQ(mv_station_reset(&e.st), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_IDLE);
    CHECK_EQ(e.st.magic, MV_STATION_MAGIC);
    /* The link is brought down, but the AP context is gone: reset does not
     * issue a second deauthenticate once have_ap was cleared. */
    CHECK_EQ(e.f.link_calls, 2);
    CHECK_EQ(e.f.link_up, false);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.stats.links, 0);
    CHECK_EQ(e.st.stats.connects, 0);
    CHECK_EQ(e.st.retries, 0);
    CHECK_EQ(e.st.last_reason, MV_STATION_REASON_NONE);
    CHECK(strcmp(mv_station_last_error(&e.st), "none") == 0);

    /* The wiring survived, so the machine is immediately reusable. */
    CHECK_EQ(mv_station_connect(&e.st, test_ssid, 4, test_pass, 8, NULL),
             MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_SCANNING);
    CHECK_EQ(e.f.scan_calls, 2);
}

TEST_CASE(station_restart_while_connected)
{
    env_t e;

    env_start(&e);
    env_connected(&e);
    CHECK_EQ(e.f.disc_calls, 0);

    /* connect() with a different SSID while a link is up: tear down first. */
    CHECK_EQ(mv_station_connect(&e.st, (const uint8_t *)"Other", 5,
                                test_pass, 8, NULL), MV_OK);
    CHECK_EQ(e.st.state, MV_STATION_SCANNING);
    CHECK_EQ(e.f.link_up, false);
    CHECK_EQ(e.f.link_reason, MV_STATION_REASON_USER);
    CHECK_EQ(e.f.disc_calls, 1);
    CHECK_EQ(e.st.stats.restarts, 1);
    CHECK_EQ(e.st.retries, 0);
}
