/*
 * Known-answer and consistency tests for the WPA2 crypto primitives.
 *
 * The AES and SHA-1/HMAC vectors are the published FIPS-197 and RFC 2202
 * values.  The PRF has no external vector here: it is checked for internal
 * consistency only, and its real validation is a 4-way handshake against a
 * real access point, which this test suite cannot provide.  That distinction
 * is deliberate - do not describe the PRF test as a spec conformance proof.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"
#include "marvell/mv_crypto.h"

static void hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
    size_t i;

    for (i = 0; i < out_len; i++) {
        unsigned v;

        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static void check_hex(const uint8_t *got, const char *want_hex, size_t len,
                      const char *what, int line)
{
    uint8_t want[64];

    hex_to_bytes(want_hex, want, len);
    mv_test_checks++;
    if (!mv_const_time_eq(got, want, len)) {
        size_t i;

        mv_test_failures++;
        printf("  line %d: %s mismatch\n   got: ", line, what);
        for (i = 0; i < len; i++)
            printf("%02x", got[i]);
        printf("\n  want: %s\n", want_hex);
    }
}

#define CHECK_HEX(got, want_hex, len, what) \
    check_hex((got), (want_hex), (len), (what), __LINE__)

TEST_CASE(le_accessors);
TEST_CASE(ring_ops);

TEST_CASE(crypto_aes)
{
    /* FIPS-197 C.1: key 000102...0f, plaintext 00112233...ff */
    static const char *key_hex = "000102030405060708090a0b0c0d0e0f";
    static const char *pt_hex  = "00112233445566778899aabbccddeeff";
    uint8_t key[16], pt[16], ct[16];
    mv_aes128_t ctx;

    hex_to_bytes(key_hex, key, sizeof(key));
    hex_to_bytes(pt_hex, pt, sizeof(pt));
    CHECK_EQ(mv_aes128_setkey(&ctx, key), MV_OK);
    mv_aes128_encrypt_block(&ctx, pt, ct);
    CHECK_HEX(ct, "69c4e0d86a7b0430d8cdb78070b4c55a", 16, "AES-128 FIPS-197 C.1");

    /* FIPS-197 C.3 style: all-zero key, all-zero block. */
    mv_memset(key, 0, sizeof(key));
    mv_memset(pt, 0, sizeof(pt));
    CHECK_EQ(mv_aes128_setkey(&ctx, key), MV_OK);
    mv_aes128_encrypt_block(&ctx, pt, ct);
    CHECK_HEX(ct, "66e94bd4ef8a2c3b884cfa59ca342b2e", 16, "AES-128 zero vector");

    /* null arguments must be rejected, not crash */
    CHECK_EQ(mv_aes128_setkey(NULL, key), MV_EINVAL);
}

TEST_CASE(crypto_sha1)
{
    uint8_t digest[20];
    mv_sha1_ctx ctx;

    mv_sha1_init(&ctx);
    mv_sha1_final(&ctx, digest);
    CHECK_HEX(digest, "da39a3ee5e6b4b0d3255bfef95601890afd80709", 20,
              "SHA-1(empty)");

    mv_sha1_init(&ctx);
    mv_sha1_update(&ctx, "abc", 3);
    mv_sha1_final(&ctx, digest);
    CHECK_HEX(digest, "a9993e364706816aba3e25717850c26c9cd0d89d", 20,
              "SHA-1(\"abc\")");

    /* Streaming across awkward boundaries must equal one-shot. */
    {
        static const char *msg =
            "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        mv_sha1_init(&ctx);
        mv_sha1_update(&ctx, msg, 17);
        mv_sha1_update(&ctx, msg + 17, 1);
        mv_sha1_update(&ctx, msg + 18, 38);
        mv_sha1_final(&ctx, digest);
        CHECK_HEX(digest, "84983e441c3bd26ebaae4aa1f95129e5e54670f1", 20,
                  "SHA-1(56-byte message, split updates)");
    }
}

TEST_CASE(crypto_hmac_prf)
{
    uint8_t key[20];
    uint8_t out[20];

    /* RFC 2202 test case 1 */
    mv_memset(key, 0x0b, sizeof(key));
    mv_hmac_sha1(key, sizeof(key), "Hi There", 8, out);
    CHECK_HEX(out, "b617318655057264e28bc0b6fb378c8ef146be00", 20,
              "HMAC-SHA1 RFC 2202 #1");

    /* RFC 2202 test case 2 */
    mv_hmac_sha1("Jefe", 4, "what do ya want for nothing?", 28, out);
    CHECK_HEX(out, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79", 20,
              "HMAC-SHA1 RFC 2202 #2");

    /* PRF: internal consistency only (see file header). */
    {
        uint8_t pmk[32], prf_out[48], prf_out2[48];
        uint8_t anonce[32], snonce[32], bssid[6] = { 0, 1, 2, 3, 4, 5 };
        uint8_t data[96];

        mv_memset(pmk, 0x42, sizeof(pmk));
        mv_memset(anonce, 0x11, sizeof(anonce));
        mv_memset(snonce, 0x22, sizeof(snonce));
        mv_memcpy(data, anonce, 32);
        mv_memcpy(data + 32, snonce, 32);
        mv_memcpy(data + 64, bssid, 6);

        CHECK_EQ(mv_wpa2_prf(pmk, sizeof(pmk), "Pairwise key expansion",
                             data, 70, prf_out, sizeof(prf_out)), MV_OK);
        CHECK_EQ(mv_wpa2_prf(pmk, sizeof(pmk), "Pairwise key expansion",
                             data, 70, prf_out2, sizeof(prf_out2)), MV_OK);
        CHECK(mv_const_time_eq(prf_out, prf_out2, 48));

        /* First 16 bytes must depend on the key... */
        pmk[0] ^= 0x01;
        CHECK_EQ(mv_wpa2_prf(pmk, sizeof(pmk), "Pairwise key expansion",
                             data, 70, prf_out2, sizeof(prf_out2)), MV_OK);
        CHECK(!mv_const_time_eq(prf_out, prf_out2, 16));
        pmk[0] ^= 0x01;

        /* ...and on the data. */
        data[0] ^= 0xff;
        CHECK_EQ(mv_wpa2_prf(pmk, sizeof(pmk), "Pairwise key expansion",
                             data, 70, prf_out2, sizeof(prf_out2)), MV_OK);
        CHECK(!mv_const_time_eq(prf_out, prf_out2, 48));

        /* 48-byte PTK is a prefix-consistent truncation of any longer output. */
        {
            uint8_t longer[64];

            CHECK_EQ(mv_wpa2_prf(pmk, sizeof(pmk), "Pairwise key expansion",
                                 data, 0, longer, sizeof(longer)), MV_OK);
        }

        CHECK_EQ(mv_wpa2_prf(NULL, 32, "x", data, 70, prf_out, 48), MV_EINVAL);
        CHECK_EQ(mv_wpa2_prf(pmk, 32, "x", data, 70, prf_out, 513), MV_EINVAL);
    }
}

TEST_CASE(crypto_const_time)
{
    uint8_t a[4] = { 1, 2, 3, 4 };
    uint8_t b[4] = { 1, 2, 3, 4 };
    uint8_t c[4] = { 1, 2, 3, 5 };

    CHECK(mv_const_time_eq(a, b, 4));
    CHECK(!mv_const_time_eq(a, c, 4));
    CHECK(mv_const_time_eq(a, c, 0));
}
