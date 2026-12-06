/*
 * MarvellAirPort - tests for AES decryption/key unwrap, PBKDF2 and the
 * WPA2-PSK 4-Way Handshake.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include <string.h>

#include "marvell/mv_crypto.h"
#include "marvell/mv_wpa.h"

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static uint8_t hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return (uint8_t)(c - '0');
    if (c >= 'a' && c <= 'f')
        return (uint8_t)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F')
        return (uint8_t)(c - 'A' + 10);
    return 0;
}

static void hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
    size_t i;

    for (i = 0; i < out_len; i++)
        out[i] = (uint8_t)((hex_nibble(hex[2 * i]) << 4) |
                           hex_nibble(hex[2 * i + 1]));
}

static int all_zero(const uint8_t *p, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++)
        if (p[i])
            return 0;
    return 1;
}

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

static uint64_t get_be64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;

    for (i = 0; i < 8; i++)
        v = (v << 8) | (uint64_t)p[i];
    return v;
}

/* RFC 3394 section 2.2.1 wrap, used to build message 3 key data. */
static mv_status_t test_wrap(const uint8_t kek[16], const uint8_t *plain,
                             size_t plain_len, uint8_t *out, size_t out_cap,
                             size_t *out_len)
{
    mv_aes128_t aes;
    uint8_t a[8];
    uint8_t block[16];
    size_t n, i;
    int j;

    if (!plain || !out || !out_len || plain_len < 16 || (plain_len % 8) != 0)
        return MV_EINVAL;
    if (out_cap < plain_len + 8)
        return MV_ENOSPC;
    if (mv_aes128_setkey(&aes, kek) != MV_OK)
        return MV_EINVAL;

    n = plain_len / 8;
    memset(a, 0xa6, sizeof(a));
    memcpy(out + 8, plain, plain_len);

    for (j = 0; j < 6; j++) {
        for (i = 1; i <= n; i++) {
            uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;
            size_t k;

            memcpy(block, a, 8);
            memcpy(block + 8, out + 8 + (i - 1) * 8, 8);
            mv_aes128_encrypt_block(&aes, block, block);
            for (k = 0; k < 8; k++)
                a[k] = (uint8_t)(block[k] ^ (uint8_t)(t >> (56 - 8 * k)));
            memcpy(out + 8 + (i - 1) * 8, block + 8, 8);
        }
    }
    memcpy(out, a, 8);
    *out_len = plain_len + 8;
    return MV_OK;
}

/* ------------------------------------------------------------------ */
/* AES inverse cipher (FIPS-197 C.1) and round-trip                    */
/* ------------------------------------------------------------------ */

TEST_CASE(crypto_aes_decrypt)
{
    static const char *key_hex = "000102030405060708090a0b0c0d0e0f";
    static const char *pt_hex = "00112233445566778899aabbccddeeff";
    static const char *ct_hex = "69c4e0d86a7b0430d8cdb78070b4c55a";
    uint8_t key[16], pt[16], ct[16], out[16];
    mv_aes128_t aes;
    int v;

    hex_to_bytes(key_hex, key, sizeof(key));
    hex_to_bytes(pt_hex, pt, sizeof(pt));
    hex_to_bytes(ct_hex, ct, sizeof(ct));

    CHECK_EQ(mv_aes128_setkey(&aes, key), MV_OK);
    mv_aes128_encrypt_block(&aes, pt, out);
    CHECK_MEM(out, ct, sizeof(ct));

    mv_aes128_decrypt_block(&aes, ct, out);
    CHECK_MEM(out, pt, sizeof(pt));

    /* Second known-answer vector: all-zero key and block. */
    memset(key, 0, sizeof(key));
    memset(pt, 0, sizeof(pt));
    hex_to_bytes("66e94bd4ef8a2c3b884cfa59ca342b2e", ct, sizeof(ct));
    CHECK_EQ(mv_aes128_setkey(&aes, key), MV_OK);
    mv_aes128_encrypt_block(&aes, pt, out);
    CHECK_MEM(out, ct, sizeof(ct));
    mv_aes128_decrypt_block(&aes, ct, out);
    CHECK_MEM(out, pt, sizeof(pt));

    /* Every single-byte block pattern must survive encrypt -> decrypt. */
    for (v = 0; v < 256; v++) {
        uint8_t block[16], enc[16], dec[16];

        memset(block, v, sizeof(block));
        mv_aes128_encrypt_block(&aes, block, enc);
        mv_aes128_decrypt_block(&aes, enc, dec);
        CHECK_MEM(dec, block, sizeof(block));
    }

    /* NULL handling must not fault. */
    mv_aes128_decrypt_block(NULL, ct, out);
    mv_aes128_decrypt_block(&aes, NULL, out);
    mv_aes128_decrypt_block(&aes, ct, NULL);
}

/* ------------------------------------------------------------------ */
/* RFC 3394 key unwrap                                                */
/* ------------------------------------------------------------------ */

TEST_CASE(crypto_aes_unwrap)
{
    /* RFC 3394 section 4.1: 128-bit KEK, 128-bit key. */
    uint8_t kek[16], wrapped[24], out[64], tmp[64];
    uint8_t plain_expected[16];
    uint8_t plain32[32], wrapped32[40], back[32];
    size_t out_len = 0;
    size_t wrapped_len = 0;
    size_t i;

    hex_to_bytes("000102030405060708090a0b0c0d0e0f", kek, sizeof(kek));
    hex_to_bytes("1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5",
                 wrapped, sizeof(wrapped));
    hex_to_bytes("00112233445566778899aabbccddeeff",
                 plain_expected, sizeof(plain_expected));

    CHECK_EQ(mv_aes_unwrap_key(kek, wrapped, sizeof(wrapped), out, sizeof(out),
                               &out_len), MV_OK);
    CHECK_EQ(out_len, 16);
    CHECK_MEM(out, plain_expected, sizeof(plain_expected));

    /* Round trip through an independent RFC 3394 wrap implementation. */
    for (i = 0; i < sizeof(plain32); i++)
        plain32[i] = (uint8_t)(i * 7 + 3);
    CHECK_EQ(test_wrap(kek, plain32, sizeof(plain32), wrapped32,
                       sizeof(wrapped32), &wrapped_len), MV_OK);
    CHECK_EQ(wrapped_len, 40);
    CHECK_EQ(mv_aes_unwrap_key(kek, wrapped32, wrapped_len, back, sizeof(back),
                               &out_len), MV_OK);
    CHECK_EQ(out_len, 32);
    CHECK_MEM(back, plain32, sizeof(plain32));

    /* The RFC vector must also survive our own wrap. */
    CHECK_EQ(test_wrap(kek, plain_expected, sizeof(plain_expected), tmp,
                       sizeof(tmp), &wrapped_len), MV_OK);
    CHECK_EQ(wrapped_len, 24);
    CHECK_MEM(tmp, wrapped, sizeof(wrapped));

    /* Wrong KEK: recovered AIV check fails, no plaintext is returned. */
    kek[0] ^= 0x01;
    memset(out, 0xaa, sizeof(out));
    CHECK_EQ(mv_aes_unwrap_key(kek, wrapped, sizeof(wrapped), out, sizeof(out),
                               &out_len), MV_EBADMSG);
    CHECK_EQ(out_len, 0);
    CHECK(all_zero(out, 16));
    kek[0] ^= 0x01;

    /* Length rules: RFC 3394 section 2.2.2 needs n >= 2 64-bit blocks. */
    CHECK_EQ(mv_aes_unwrap_key(kek, wrapped, 16, out, sizeof(out), &out_len),
             MV_EINVAL);
    CHECK_EQ(mv_aes_unwrap_key(kek, wrapped, 23, out, sizeof(out), &out_len),
             MV_EINVAL);
    CHECK_EQ(mv_aes_unwrap_key(kek, wrapped, 25, out, sizeof(out), &out_len),
             MV_EINVAL);
    CHECK_EQ(mv_aes_unwrap_key(kek, wrapped, sizeof(wrapped), out, 15,
                               &out_len), MV_ENOSPC);
}

/* ------------------------------------------------------------------ */
/* PBKDF2-HMAC-SHA1 (RFC 6070)                                        */
/* ------------------------------------------------------------------ */

TEST_CASE(crypto_pbkdf2)
{
    static const uint8_t pass[] = "password";
    static const uint8_t salt[] = "salt";
    uint8_t out[40];
    uint8_t want[40];

    hex_to_bytes("0c60c80f961f0e71f3a9b524af6012062fe037a6", want, 20);
    CHECK_EQ(mv_pbkdf2_sha1(pass, 8, salt, 4, 1, out, 20), MV_OK);
    CHECK_MEM(out, want, 20);

    hex_to_bytes("ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957", want, 20);
    CHECK_EQ(mv_pbkdf2_sha1(pass, 8, salt, 4, 2, out, 20), MV_OK);
    CHECK_MEM(out, want, 20);

    hex_to_bytes("4b007901b765489abead49d926f721d065a429c1", want, 20);
    CHECK_EQ(mv_pbkdf2_sha1(pass, 8, salt, 4, 4096, out, 20), MV_OK);
    CHECK_MEM(out, want, 20);

    /*
     * dkLen = 40 for the c = 1 vector: the first 20 bytes are RFC 6070's
     * T_1; the second 20 are T_2, computed with Python hashlib.pbkdf2_hmac
     * and cross-checked against the RFC 6070 block-2 structure.
     */
    hex_to_bytes("0c60c80f961f0e71f3a9b524af6012062fe037a6"
                 "e0f0eb94fe8fc46bdc637164ac2e7a8e3f9d2e83", want, 40);
    CHECK_EQ(mv_pbkdf2_sha1(pass, 8, salt, 4, 1, out, 40), MV_OK);
    CHECK_MEM(out, want, 40);

    CHECK_EQ(mv_pbkdf2_sha1(pass, 8, salt, 4, 0, out, 20), MV_EINVAL);
    CHECK_EQ(mv_pbkdf2_sha1(NULL, 8, salt, 4, 1, out, 20), MV_EINVAL);
    CHECK_EQ(mv_pbkdf2_sha1(pass, 8, NULL, 4, 1, out, 20), MV_EINVAL);
    CHECK_EQ(mv_pbkdf2_sha1(pass, 8, salt, 4, 1, NULL, 20), MV_EINVAL);
}

/* ------------------------------------------------------------------ */
/* PMK and PTK derivation                                             */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_pmk_passphrase)
{
    /* Well-known 802.11i test vector: passphrase "password", SSID "IEEE". */
    static const uint8_t pass[] = "password";
    static const uint8_t ssid[] = "IEEE";
    uint8_t pmk[32];
    uint8_t want[32];

    hex_to_bytes("f42c6fc52df0ebef9ebb4b90b38a5f90"
                 "2e83fe1b135a70e23aed762e9710a12e", want, sizeof(want));
    CHECK_EQ(mv_wpa_pmk_from_passphrase(pass, 8, ssid, 4, pmk), MV_OK);
    CHECK_MEM(pmk, want, sizeof(want));

    CHECK_EQ(mv_wpa_pmk_from_passphrase(pass, 7, ssid, 4, pmk), MV_EINVAL);
    CHECK_EQ(mv_wpa_pmk_from_passphrase(pass, 64, ssid, 4, pmk), MV_EINVAL);
    CHECK_EQ(mv_wpa_pmk_from_passphrase(pass, 8, ssid, 0, pmk), MV_EINVAL);
    CHECK_EQ(mv_wpa_pmk_from_passphrase(pass, 8, ssid, 33, pmk), MV_EINVAL);
    CHECK_EQ(mv_wpa_pmk_from_passphrase(NULL, 8, ssid, 4, pmk), MV_EINVAL);
}

TEST_CASE(wpa_derive_ptk)
{
    uint8_t pmk[32];
    uint8_t aa[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
    uint8_t spa[6] = { 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb };
    uint8_t anonce[32], snonce[32];
    uint8_t want_kck[16], want_kek[16], want_tk[16];
    mv_wpa_keys_t keys, swapped;

    hex_to_bytes("000102030405060708090a0b0c0d0e0f"
                 "101112131415161718191a1b1c1d1e1f", anonce, sizeof(anonce));
    hex_to_bytes("202122232425262728292a2b2c2d2e2f"
                 "303132333435363738393a3b3c3d3e3f", snonce, sizeof(snonce));
    hex_to_bytes("f42c6fc52df0ebef9ebb4b90b38a5f90"
                 "2e83fe1b135a70e23aed762e9710a12e", pmk, sizeof(pmk));

    /*
     * Expected value computed independently with Python's hmac/hashlib
     * (PRF-512 over the canonical 76-byte data block).  The ordering rule is
     * exercised because AA < SPA and ANonce < SNonce here.
     */
    hex_to_bytes("3fddcb4eee9ce4de54e1cb1a12cdd444", want_kck, 16);
    hex_to_bytes("8325c84079abcd76b1b89f8f39075727", want_kek, 16);
    hex_to_bytes("a0673585944517f86841394d3020ecae", want_tk, 16);

    CHECK_EQ(mv_wpa_derive_ptk(pmk, aa, spa, anonce, snonce, &keys), MV_OK);
    CHECK_MEM(keys.kck, want_kck, 16);
    CHECK_MEM(keys.kek, want_kek, 16);
    CHECK_MEM(keys.tk, want_tk, 16);
    CHECK_EQ(keys.gtk_valid, 0);

    /* The result must not depend on the caller's argument order. */
    CHECK_EQ(mv_wpa_derive_ptk(pmk, spa, aa, snonce, anonce, &swapped), MV_OK);
    CHECK_MEM(swapped.kck, keys.kck, 16);
    CHECK_MEM(swapped.kek, keys.kek, 16);
    CHECK_MEM(swapped.tk, keys.tk, 16);

    CHECK_EQ(mv_wpa_derive_ptk(NULL, aa, spa, anonce, snonce, &keys),
             MV_EINVAL);
    CHECK_EQ(mv_wpa_derive_ptk(pmk, aa, spa, anonce, snonce, NULL),
             MV_EINVAL);
}

/* ------------------------------------------------------------------ */
/* Handshake fixture: a simulated AP that builds real EAPOL-Key frames */
/* ------------------------------------------------------------------ */

#define TEST_MAX_TX 8

typedef struct {
    uint8_t frames[TEST_MAX_TX][MV_WPA_EAPOL_MAX];
    size_t lens[TEST_MAX_TX];
    int count;
    int fail;
} tx_log_t;

static mv_status_t tx_capture(void *ctx, const uint8_t *frame, size_t len)
{
    tx_log_t *log = (tx_log_t *)ctx;

    if (log->fail)
        return MV_EIO;
    if (log->count >= TEST_MAX_TX || len > MV_WPA_EAPOL_MAX)
        return MV_EIO;
    memcpy(log->frames[log->count], frame, len);
    log->lens[log->count] = len;
    log->count++;
    return MV_OK;
}

typedef struct {
    uint8_t bytes[MV_WPA_NONCE_LEN];
    int calls;
} nonce_src_t;

static void nonce_fixed(void *ctx, uint8_t out[MV_WPA_NONCE_LEN])
{
    nonce_src_t *src = (nonce_src_t *)ctx;

    memcpy(out, src->bytes, MV_WPA_NONCE_LEN);
    src->calls++;
}

typedef struct {
    uint8_t pmk[32];
    uint8_t aa[6], spa[6];
    uint8_t anonce[32], snonce[32];
    uint8_t rsn_ie[22];
    uint8_t gtk[16];
    mv_wpa_ctx_t w;
    mv_wpa_keys_t ap;   /* the AP's copy of the PTK */
    tx_log_t tx;
    nonce_src_t ns;
} hs_t;

static void hs_setup(hs_t *h)
{
    static const uint8_t aa[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t spa[6] = { 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb };

    memset(h, 0, sizeof(*h));
    memcpy(h->aa, aa, 6);
    memcpy(h->spa, spa, 6);
    hex_to_bytes("000102030405060708090a0b0c0d0e0f"
                 "101112131415161718191a1b1c1d1e1f", h->anonce, 32);
    hex_to_bytes("202122232425262728292a2b2c2d2e2f"
                 "303132333435363738393a3b3c3d3e3f", h->snonce, 32);
    hex_to_bytes("30140100000fac040100000fac040100000fac020000",
                 h->rsn_ie, sizeof(h->rsn_ie));
    hex_to_bytes("00112233445566778899aabbccddeeff", h->gtk, sizeof(h->gtk));
    memcpy(h->ns.bytes, h->snonce, sizeof(h->snonce));

    CHECK_EQ(mv_wpa_pmk_from_passphrase((const uint8_t *)"password", 8,
                                        (const uint8_t *)"IEEE", 4, h->pmk),
             MV_OK);
    CHECK_EQ(mv_wpa_init(&h->w, h->pmk, h->aa, h->spa, tx_capture, &h->tx,
                         nonce_fixed, &h->ns), MV_OK);
    CHECK_EQ(mv_wpa_derive_ptk(h->pmk, h->aa, h->spa, h->anonce, h->snonce,
                               &h->ap), MV_OK);
}

/* Builds an EAPOL-Key frame; returns its total length. */
static size_t build_frame(uint8_t *f, uint16_t key_info, uint16_t key_len,
                          uint64_t replay, const uint8_t nonce[32],
                          const uint8_t *kd, size_t kd_len)
{
    size_t total = 99 + kd_len;

    memset(f, 0, total);
    f[0] = 2;
    f[1] = 3;
    put_be16(f + 2, (uint16_t)(total - 4));
    f[4] = 2;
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

static int mic_valid(const uint8_t kck[16], const uint8_t *frame, size_t len)
{
    uint8_t zero[16];
    uint8_t digest[20];
    mv_hmac_sha1_ctx hmac;

    if (len < 97)
        return 0;
    memset(zero, 0, sizeof(zero));
    mv_hmac_sha1_init(&hmac, kck, 16);
    mv_hmac_sha1_update(&hmac, frame, 81);
    mv_hmac_sha1_update(&hmac, zero, sizeof(zero));
    mv_hmac_sha1_update(&hmac, frame + 97, len - 97);
    mv_hmac_sha1_final(&hmac, digest);
    return mv_const_time_eq(digest, frame + 81, 16);
}

/* Writes the message MIC into the frame (MIC field zeroed while hashing). */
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

static size_t build_m1(uint8_t *f, uint64_t replay,
                       const uint8_t anonce[32], const uint8_t *kd,
                       size_t kd_len)
{
    /* version 2 | pairwise | ACK, no MIC (802.11-2016 12.7.6.2). */
    return build_frame(f, 0x008a, 16, replay, anonce, kd, kd_len);
}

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

static size_t build_igtk_kde(uint8_t *out, uint8_t type)
{
    out[0] = 0xdd;
    out[1] = 4 + 8 + 16;
    out[2] = 0x00;
    out[3] = 0x0f;
    out[4] = 0xac;
    out[5] = type;
    memset(out + 6, 0x11, 8);   /* KeyID[2] || IPN[6] */
    memset(out + 14, 0x22, 16); /* IGTK */
    return 2 + 4 + 8 + 16;
}

static void hs_feed_m1(hs_t *h, uint64_t replay, mv_wpa_result_t *res)
{
    uint8_t f[256];
    size_t len;

    len = build_m1(f, replay, h->anonce, h->rsn_ie, sizeof(h->rsn_ie));
    CHECK_EQ(mv_wpa_rx(&h->w, f, len, res), MV_OK);
}

/* Builds and sends message 3 with the given (already encoded) key data. */
static mv_status_t hs_feed_m3(hs_t *h, uint16_t key_info, uint64_t replay,
                              const uint8_t *kd, size_t kd_len,
                              mv_wpa_result_t *res)
{
    uint8_t f[256];
    size_t len;

    len = build_frame(f, key_info, 16, replay, h->anonce, kd, kd_len);
    set_mic(h->ap.kck, f, len);
    return mv_wpa_rx(&h->w, f, len, res);
}

static size_t hs_encrypted_gtk(hs_t *h, uint8_t *out, uint8_t key_id,
                               const uint8_t *gtk, size_t gtk_len)
{
    uint8_t plain[64];
    size_t plain_len, wrapped_len = 0;

    plain_len = build_gtk_kde(plain, key_id, gtk, gtk_len, 1);
    CHECK_EQ(test_wrap(h->ap.kek, plain, plain_len, out, 64, &wrapped_len),
             MV_OK);
    return wrapped_len;
}

/* ------------------------------------------------------------------ */
/* Full 4-way handshake                                               */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_handshake)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t kde[64];
    size_t kde_len;
    const uint8_t *m2;
    size_t m2_len;
    uint8_t m4[256];
    size_t m4_len;

    hs_setup(&h);

    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);
    CHECK_EQ(h.w.state, MV_WPA_WAIT_M3);
    CHECK_EQ(h.w.m1_count, 1);
    CHECK_EQ(h.ns.calls, 1);
    CHECK_EQ(h.tx.count, 1);

    m2 = h.tx.frames[0];
    m2_len = h.tx.lens[0];
    CHECK_EQ(m2_len, 99 + sizeof(h.rsn_ie));
    CHECK_EQ(m2[0], 2);
    CHECK_EQ(m2[1], 3);
    CHECK_EQ(m2[2] << 8 | m2[3], (int)(m2_len - 4));
    CHECK_EQ(m2[4], 2);
    CHECK_EQ(m2[5] << 8 | m2[6], 0x010a);      /* version 2 | pairwise | MIC */
    CHECK_EQ(m2[7] << 8 | m2[8], 0);           /* RSN leaves Key Length 0 */
    CHECK_EQ(get_be64(m2 + 9), 1);
    CHECK_MEM(m2 + 17, h.snonce, 32);
    CHECK_EQ(m2[97] << 8 | m2[98], (int)sizeof(h.rsn_ie));
    CHECK_MEM(m2 + 99, h.rsn_ie, sizeof(h.rsn_ie));
    CHECK(!all_zero(m2 + 81, 16));
    CHECK(mic_valid(h.ap.kck, m2, m2_len));

    /* Message 3: encrypted GTK KDE, replay 2, install + secure. */
    kde_len = hs_encrypted_gtk(&h, kde, 1, h.gtk, sizeof(h.gtk));
    CHECK_EQ(kde_len, 32);
    CHECK_EQ(hs_feed_m3(&h, 0x13ca, 2, kde, kde_len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_KEYS_READY);
    CHECK_EQ(h.w.state, MV_WPA_KEY_READY);
    CHECK_EQ(h.w.m3_count, 1);
    CHECK_EQ(h.w.replay, 2u);
    CHECK_EQ(h.w.keys.gtk_valid, 1);
    CHECK_EQ(h.w.keys.gtk_len, 16);
    CHECK_EQ(h.w.keys.gtk_key_id, 1);
    CHECK_MEM(h.w.keys.gtk, h.gtk, sizeof(h.gtk));
    CHECK_MEM(h.w.keys.kck, h.ap.kck, 16);

    CHECK_EQ(mv_wpa_complete(&h.w), MV_OK);
    CHECK_EQ(h.w.state, MV_WPA_DONE);
    CHECK_EQ(h.tx.count, 2);

    memcpy(m4, h.tx.frames[1], h.tx.lens[1]);
    m4_len = h.tx.lens[1];
    CHECK_EQ(m4_len, 99);
    CHECK_EQ(m4[0], 2);
    CHECK_EQ(m4[1], 3);
    CHECK_EQ(m4[2] << 8 | m4[3], 95);
    CHECK_EQ(m4[4], 2);
    CHECK_EQ(m4[5] << 8 | m4[6], 0x030a); /* version 2 | pairwise | MIC | secure */
    CHECK_EQ(m4[7] << 8 | m4[8], 0);
    CHECK_EQ(get_be64(m4 + 9), 2);
    CHECK_EQ(m4[97] << 8 | m4[98], 0);
    CHECK(mic_valid(h.ap.kck, m4, m4_len));
    CHECK(!all_zero(m4 + 81, 16));

    /* A retransmitted message 1 after DONE must not restart the handshake. */
    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_IGNORED);
    CHECK_EQ(h.w.state, MV_WPA_DONE);
}

/* ------------------------------------------------------------------ */
/* Retransmitted message 1                                            */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_retransmit_m1)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t kde[64];
    size_t kde_len;

    hs_setup(&h);

    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);
    CHECK_EQ(h.tx.count, 1);
    CHECK_EQ(h.ns.calls, 1);

    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);
    CHECK_EQ(h.tx.count, 2);
    CHECK_EQ(h.ns.calls, 1);            /* SNonce must not be regenerated */
    CHECK_EQ(h.w.m1_count, 2);
    CHECK_EQ(h.tx.lens[1], h.tx.lens[0]);
    CHECK_MEM(h.tx.frames[1], h.tx.frames[0], h.tx.lens[0]);
    CHECK_EQ(h.w.state, MV_WPA_WAIT_M3);

    /* The cached message 2 must still lead to a usable PTK. */
    kde_len = hs_encrypted_gtk(&h, kde, 1, h.gtk, sizeof(h.gtk));
    CHECK_EQ(hs_feed_m3(&h, 0x13ca, 2, kde, kde_len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_KEYS_READY);
}

/* ------------------------------------------------------------------ */
/* MIC failure                                                        */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_mic_failure)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t kde[64];
    uint8_t f[256];
    size_t kde_len, len;

    hs_setup(&h);
    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);

    kde_len = hs_encrypted_gtk(&h, kde, 1, h.gtk, sizeof(h.gtk));
    len = build_frame(f, 0x13ca, 16, 2, h.anonce, kde, kde_len);
    set_mic(h.ap.kck, f, len);
    f[95] ^= 0x01;   /* last MIC byte */

    CHECK_EQ(mv_wpa_rx(&h.w, f, len, &res), MV_EBADMSG);
    CHECK_EQ(res, MV_WPA_ERROR);
    CHECK_EQ(h.w.state, MV_WPA_WAIT_M3);
    CHECK_EQ(h.w.errors, 1);
    CHECK_EQ(h.w.keys.gtk_valid, 0);

    /* A following valid message 3 must still succeed. */
    CHECK_EQ(hs_feed_m3(&h, 0x13ca, 2, kde, kde_len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_KEYS_READY);
    CHECK_EQ(h.w.errors, 1);
}

/* ------------------------------------------------------------------ */
/* Replay counter rules                                               */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_replay)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t kde[64];
    size_t kde_len;

    hs_setup(&h);
    hs_feed_m1(&h, 5, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);

    kde_len = hs_encrypted_gtk(&h, kde, 1, h.gtk, sizeof(h.gtk));

    /* Equal and lower counters are out of order, not malformed. */
    CHECK_EQ(hs_feed_m3(&h, 0x13ca, 5, kde, kde_len, &res), MV_ESTATE);
    CHECK_EQ(res, MV_WPA_ERROR);
    CHECK_EQ(h.w.state, MV_WPA_WAIT_M3);
    CHECK_EQ(hs_feed_m3(&h, 0x13ca, 4, kde, kde_len, &res), MV_ESTATE);
    CHECK_EQ(h.w.state, MV_WPA_WAIT_M3);

    CHECK_EQ(hs_feed_m3(&h, 0x13ca, 6, kde, kde_len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_KEYS_READY);
    CHECK_EQ(h.w.replay, 6u);

    /* Once ready, a repeated message 3 is out of order too. */
    CHECK_EQ(hs_feed_m3(&h, 0x13ca, 7, kde, kde_len, &res), MV_ESTATE);
}

/* ------------------------------------------------------------------ */
/* Truncated / malformed / not-applicable frames                      */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_bad_frames)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t f[320];
    uint8_t copy[320];
    size_t len;

    hs_setup(&h);

    /* Message 3 before message 1: valid frame, wrong state. */
    {
        uint8_t kde[64];
        size_t kde_len = hs_encrypted_gtk(&h, kde, 1, h.gtk, sizeof(h.gtk));

        len = build_frame(f, 0x13ca, 16, 2, h.anonce, kde, kde_len);
        CHECK_EQ(mv_wpa_rx(&h.w, f, len, &res), MV_ESTATE);
        CHECK_EQ(res, MV_WPA_ERROR);
        CHECK_EQ(h.w.state, MV_WPA_IDLE);
    }

    /* Structurally truncated frames. */
    CHECK_EQ(mv_wpa_rx(&h.w, f, 0, &res), MV_EBADMSG);
    CHECK_EQ(mv_wpa_rx(&h.w, f, 3, &res), MV_EBADMSG);

    len = build_m1(f, 1, h.anonce, h.rsn_ie, sizeof(h.rsn_ie));
    memcpy(copy, f, len);
    CHECK_EQ(mv_wpa_rx(&h.w, copy, len - 1, &res), MV_EBADMSG);

    /* Declared key_data_len larger than what the EAPOL length covers. */
    memcpy(copy, f, len);
    put_be16(copy + 97, (uint16_t)(sizeof(h.rsn_ie) + 1));
    CHECK_EQ(mv_wpa_rx(&h.w, copy, len, &res), MV_EBADMSG);

    /* EAPOL body length longer than 256-byte MV_WPA_EAPOL_MAX. */
    memset(copy, 0, sizeof(copy));
    copy[0] = 2;
    copy[1] = 3;
    put_be16(copy + 2, 300);
    CHECK_EQ(mv_wpa_rx(&h.w, copy, 304, &res), MV_EBADMSG);

    /* Not-applicable frames: EAPOL-Start, WPA1 descriptor, message 2 shape,
     * group-key frame, EAPOL-Key Request. */
    copy[0] = 2;
    copy[1] = 0;
    put_be16(copy + 2, 0);
    CHECK_EQ(mv_wpa_rx(&h.w, copy, 4, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_IGNORED);

    memcpy(copy, f, len);
    copy[4] = 254;
    CHECK_EQ(mv_wpa_rx(&h.w, copy, len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_IGNORED);

    memcpy(copy, f, len);
    put_be16(copy + 5, 0x010a);   /* MIC, no ACK: message 2 shape */
    CHECK_EQ(mv_wpa_rx(&h.w, copy, len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_IGNORED);

    memcpy(copy, f, len);
    put_be16(copy + 5, 0x000a);   /* pairwise but no ACK/MIC */
    CHECK_EQ(mv_wpa_rx(&h.w, copy, len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_IGNORED);

    memcpy(copy, f, len);
    put_be16(copy + 5, 0x0082);   /* ACK, group key (no pairwise) */
    CHECK_EQ(mv_wpa_rx(&h.w, copy, len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_IGNORED);

    memcpy(copy, f, len);
    put_be16(copy + 5, 0x088a);   /* request bit */
    CHECK_EQ(mv_wpa_rx(&h.w, copy, len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_IGNORED);

    /* Message 1 with empty key data is legal: message 2 carries no key data. */
    len = build_m1(f, 1, h.anonce, NULL, 0);
    CHECK_EQ(mv_wpa_rx(&h.w, f, len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_SENT_M2);
    CHECK_EQ(h.tx.lens[0], 99);
    CHECK_EQ(h.tx.frames[0][97], 0);
    CHECK_EQ(h.tx.frames[0][98], 0);
}

/* ------------------------------------------------------------------ */
/* Plaintext GTK key data and IGTK KDE                                */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_plaintext_gtk)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t kd[128];
    size_t off = 0;

    hs_setup(&h);
    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);

    /* IGTK KDE first (must be parsed and ignored), then a plaintext GTK. */
    off = build_igtk_kde(kd, 9);
    off += build_gtk_kde(kd + off, 2, h.gtk, sizeof(h.gtk), 1);

    CHECK_EQ(hs_feed_m3(&h, 0x03ca, 2, kd, off, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_KEYS_READY);
    CHECK_EQ(h.w.keys.gtk_valid, 1);
    CHECK_EQ(h.w.keys.gtk_key_id, 2);
    CHECK_EQ(h.w.keys.gtk_len, 16);
    CHECK_MEM(h.w.keys.gtk, h.gtk, 16);
}

/* The task wire contract also names 0x0F/0x10 (GTK) and 0x0E (IGTK). */
TEST_CASE(wpa_kde_alt_types)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t kd[128];
    size_t off = 0;

    hs_setup(&h);
    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);
    off = build_igtk_kde(kd, 0x0e);
    off += build_gtk_kde(kd + off, 1, h.gtk, sizeof(h.gtk), 0x0f);
    CHECK_EQ(hs_feed_m3(&h, 0x03ca, 2, kd, off, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_KEYS_READY);
    CHECK_EQ(h.w.keys.gtk_key_id, 1);
    CHECK_MEM(h.w.keys.gtk, h.gtk, 16);

    /* Same again with the 0x10 GTK alias, after a reset. */
    mv_wpa_reset(&h.w);
    res = MV_WPA_IGNORED;
    hs_feed_m1(&h, 9, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);
    off = build_gtk_kde(kd, 3, h.gtk, sizeof(h.gtk), 0x10);
    CHECK_EQ(hs_feed_m3(&h, 0x03ca, 10, kd, off, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_KEYS_READY);
    CHECK_EQ(h.w.keys.gtk_key_id, 3);
}

/* ------------------------------------------------------------------ */
/* Send callback failure                                              */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_send_failure)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t f[256];
    size_t len;

    hs_setup(&h);
    len = build_m1(f, 1, h.anonce, h.rsn_ie, sizeof(h.rsn_ie));

    h.tx.fail = 1;
    CHECK_EQ(mv_wpa_rx(&h.w, f, len, &res), MV_EIO);
    CHECK_EQ(res, MV_WPA_ERROR);
    CHECK_EQ(h.w.state, MV_WPA_IDLE);     /* no half-open state on failure */

    h.tx.fail = 0;
    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);
    CHECK_EQ(h.w.state, MV_WPA_WAIT_M3);

    /* A failed retransmission keeps us in WAIT_M3 with the cached frame. */
    h.tx.fail = 1;
    CHECK_EQ(mv_wpa_rx(&h.w, f, len, &res), MV_EIO);
    CHECK_EQ(res, MV_WPA_ERROR);
    CHECK_EQ(h.w.state, MV_WPA_WAIT_M3);
    h.tx.fail = 0;
    hs_feed_m1(&h, 1, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);
}

/* ------------------------------------------------------------------ */
/* Reset                                                              */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_reset)
{
    hs_t h;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t kde[64];
    uint8_t pmk_before[32];
    size_t kde_len;

    hs_setup(&h);
    hs_feed_m1(&h, 1, &res);
    kde_len = hs_encrypted_gtk(&h, kde, 1, h.gtk, sizeof(h.gtk));
    CHECK_EQ(hs_feed_m3(&h, 0x13ca, 2, kde, kde_len, &res), MV_OK);
    CHECK_EQ(res, MV_WPA_KEYS_READY);
    memcpy(pmk_before, h.w.pmk, sizeof(pmk_before));

    mv_wpa_reset(&h.w);
    CHECK_EQ(h.w.state, MV_WPA_IDLE);
    CHECK_EQ(h.w.replay, 0u);
    CHECK_EQ(h.w.m1_count, 0u);
    CHECK_EQ(h.w.m3_count, 0u);
    CHECK(all_zero(h.w.keys.kck, 16));
    CHECK_EQ(h.w.keys.gtk_valid, 0);
    CHECK_MEM(h.w.pmk, pmk_before, sizeof(pmk_before));
    CHECK_MEM(h.w.aa, h.aa, 6);
    CHECK_MEM(h.w.spa, h.spa, 6);

    /* The context is reusable for the next association. */
    hs_feed_m1(&h, 7, &res);
    CHECK_EQ(res, MV_WPA_SENT_M2);
    CHECK_EQ(h.w.state, MV_WPA_WAIT_M3);
}

/* ------------------------------------------------------------------ */
/* API validation                                                     */
/* ------------------------------------------------------------------ */

TEST_CASE(wpa_init_validation)
{
    uint8_t pmk[32];
    uint8_t aa[6] = { 0 };
    uint8_t spa[6] = { 0 };
    mv_wpa_ctx_t w;
    mv_wpa_result_t res = MV_WPA_IGNORED;
    uint8_t frame[4] = { 2, 0, 0, 0 };

    memset(pmk, 0, sizeof(pmk));

    CHECK_EQ(mv_wpa_init(NULL, pmk, aa, spa, NULL, NULL, NULL, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_wpa_init(&w, NULL, aa, spa, NULL, NULL, NULL, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_wpa_init(&w, pmk, NULL, spa, NULL, NULL, NULL, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_wpa_init(&w, pmk, aa, NULL, NULL, NULL, NULL, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_wpa_init(&w, pmk, aa, spa, NULL, NULL, NULL, NULL),
             MV_EINVAL);
    CHECK_EQ(mv_wpa_init(&w, pmk, aa, spa, tx_capture, NULL, NULL, NULL),
             MV_EINVAL);

    CHECK_EQ(mv_wpa_init(&w, pmk, aa, spa, tx_capture, NULL, nonce_fixed,
                         NULL), MV_OK);
    CHECK_EQ(mv_wpa_complete(&w), MV_ESTATE);
    CHECK_EQ(mv_wpa_rx(&w, frame, sizeof(frame), NULL), MV_EINVAL);
    CHECK_EQ(mv_wpa_rx(NULL, frame, sizeof(frame), &res), MV_EINVAL);
    CHECK_EQ(mv_wpa_rx(&w, NULL, sizeof(frame), &res), MV_EINVAL);
}
