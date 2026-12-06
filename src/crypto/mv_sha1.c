/*
 * SHA-1 + HMAC-SHA1 + 802.11i PRF.
 *
 * SHA-1 is required only because WPA2's key derivation and the PMKID are
 * defined over HMAC-SHA1.  Nothing else in the driver uses it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_crypto.h"
#include "marvell/mv_types.h"

static uint32_t rol32(uint32_t v, uint32_t n)
{
    return (v << n) | (v >> (32 - n));
}

void mv_sha1_init(mv_sha1_ctx *ctx)
{
    ctx->h[0] = 0x67452301u;
    ctx->h[1] = 0xEFCDAB89u;
    ctx->h[2] = 0x98BADCFEu;
    ctx->h[3] = 0x10325476u;
    ctx->h[4] = 0xC3D2E1F0u;
    ctx->total = 0;
    ctx->buf_len = 0;
}

static void sha1_compress(uint32_t h[5], const uint8_t block[64])
{
    uint32_t w[80];
    uint32_t a, b, c, d, e;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               (uint32_t)block[i * 4 + 3];
    for (i = 16; i < 80; i++)
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4];

    for (i = 0; i < 80; i++) {
        uint32_t f, k, t;

        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = t;
    }

    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

void mv_sha1_update(mv_sha1_ctx *ctx, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;

    ctx->total += len;

    if (ctx->buf_len) {
        size_t take = MV_SHA1_BLOCK_LEN - ctx->buf_len;

        if (take > len)
            take = len;
        mv_memcpy(ctx->buf + ctx->buf_len, p, take);
        ctx->buf_len += (uint32_t)take;
        p += take;
        len -= take;
        if (ctx->buf_len == MV_SHA1_BLOCK_LEN) {
            sha1_compress(ctx->h, ctx->buf);
            ctx->buf_len = 0;
        }
    }
    while (len >= MV_SHA1_BLOCK_LEN) {
        sha1_compress(ctx->h, p);
        p += MV_SHA1_BLOCK_LEN;
        len -= MV_SHA1_BLOCK_LEN;
    }
    if (len) {
        mv_memcpy(ctx->buf, p, len);
        ctx->buf_len = (uint32_t)len;
    }
}

void mv_sha1_final(mv_sha1_ctx *ctx, uint8_t out[MV_SHA1_DIGEST_LEN])
{
    uint64_t bits = ctx->total * 8;
    uint8_t pad[72];
    size_t pad_len;
    int i;

    /* 0x80, zero fill, then the 64-bit big-endian bit count. */
    pad_len = (ctx->buf_len < 56) ? (56 - ctx->buf_len)
                                  : (120 - ctx->buf_len);
    mv_memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    for (i = 0; i < 8; i++)
        pad[pad_len + (size_t)i] = (uint8_t)(bits >> (56 - 8 * i));
    mv_sha1_update(ctx, pad, pad_len + 8);

    for (i = 0; i < 5; i++) {
        out[i * 4]     = (uint8_t)(ctx->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(ctx->h[i]);
    }
}

void mv_hmac_sha1_init(mv_hmac_sha1_ctx *ctx, const void *key, size_t key_len)
{
    uint8_t k[MV_SHA1_BLOCK_LEN];
    uint8_t pad[MV_SHA1_BLOCK_LEN];
    size_t i;

    mv_memset(k, 0, sizeof(k));
    if (key_len > sizeof(k)) {
        mv_sha1_init(&ctx->inner);
        mv_sha1_update(&ctx->inner, key, key_len);
        mv_sha1_final(&ctx->inner, k);
    } else {
        mv_memcpy(k, key, key_len);
    }

    for (i = 0; i < sizeof(k); i++)
        pad[i] = (uint8_t)(k[i] ^ 0x36);
    mv_sha1_init(&ctx->inner);
    mv_sha1_update(&ctx->inner, pad, sizeof(pad));

    for (i = 0; i < sizeof(k); i++)
        pad[i] = (uint8_t)(k[i] ^ 0x5c);
    mv_sha1_init(&ctx->outer);
    mv_sha1_update(&ctx->outer, pad, sizeof(pad));

    mv_memset(k, 0, sizeof(k));
    mv_memset(pad, 0, sizeof(pad));
}

void mv_hmac_sha1_update(mv_hmac_sha1_ctx *ctx, const void *data, size_t len)
{
    mv_sha1_update(&ctx->inner, data, len);
}

void mv_hmac_sha1_final(mv_hmac_sha1_ctx *ctx, uint8_t out[MV_SHA1_DIGEST_LEN])
{
    uint8_t digest[MV_SHA1_DIGEST_LEN];

    mv_sha1_final(&ctx->inner, digest);
    mv_sha1_update(&ctx->outer, digest, sizeof(digest));
    mv_sha1_final(&ctx->outer, out);
    mv_memset(digest, 0, sizeof(digest));
}

void mv_hmac_sha1(const void *key, size_t key_len,
                  const void *data, size_t data_len,
                  uint8_t out[MV_SHA1_DIGEST_LEN])
{
    mv_hmac_sha1_ctx ctx;

    mv_hmac_sha1_init(&ctx, key, key_len);
    mv_hmac_sha1_update(&ctx, data, data_len);
    mv_hmac_sha1_final(&ctx, out);
}

int mv_wpa2_prf(const uint8_t *key, size_t key_len,
                const char *label, const uint8_t *data, size_t data_len,
                uint8_t *out, size_t out_len)
{
    mv_hmac_sha1_ctx hmac;
    uint8_t zero = 0x00;
    uint8_t counter = 1;
    size_t produced = 0;

    if (!key || !out || !label || out_len > 512)
        return MV_EINVAL;

    /* P = HMAC(K, "label" || 0x00 || data || i), concatenated for i = 1.. */
    while (produced < out_len) {
        uint8_t digest[MV_SHA1_DIGEST_LEN];
        size_t take = out_len - produced;

        mv_hmac_sha1_init(&hmac, key, key_len);
        mv_hmac_sha1_update(&hmac, label, mv_strlen(label));
        mv_hmac_sha1_update(&hmac, &zero, 1);
        mv_hmac_sha1_update(&hmac, data, data_len);
        mv_hmac_sha1_update(&hmac, &counter, 1);
        mv_hmac_sha1_final(&hmac, digest);

        if (take > sizeof(digest))
            take = sizeof(digest);
        mv_memcpy(out + produced, digest, take);
        produced += take;
        counter++;
        mv_memset(digest, 0, sizeof(digest));
    }
    return MV_OK;
}

mv_status_t mv_pbkdf2_sha1(const uint8_t *pass, size_t pass_len,
                           const uint8_t *salt, size_t salt_len,
                           uint32_t iterations,
                           uint8_t *out, size_t out_len)
{
    mv_hmac_sha1_ctx hmac;
    uint32_t block = 1;
    size_t done = 0;

    if (!pass || !salt || !out || iterations == 0)
        return MV_EINVAL;

    /* RFC 8018 section 5.2: DK = T_1 || T_2 || ... with
     * T_i = U_1 xor U_2 xor ... xor U_c,
     * U_1 = PRF(P, S || INT(i)), U_j = PRF(P, U_{j-1}), INT(i) big-endian. */
    while (done < out_len) {
        uint8_t u[MV_SHA1_DIGEST_LEN];
        uint8_t t[MV_SHA1_DIGEST_LEN];
        uint8_t be[4];
        uint32_t n;
        size_t take = out_len - done;
        size_t k;

        be[0] = (uint8_t)(block >> 24);
        be[1] = (uint8_t)(block >> 16);
        be[2] = (uint8_t)(block >> 8);
        be[3] = (uint8_t)block;

        mv_hmac_sha1_init(&hmac, pass, pass_len);
        mv_hmac_sha1_update(&hmac, salt, salt_len);
        mv_hmac_sha1_update(&hmac, be, sizeof(be));
        mv_hmac_sha1_final(&hmac, u);

        mv_memcpy(t, u, sizeof(t));
        for (n = 1; n < iterations; n++) {
            mv_hmac_sha1_init(&hmac, pass, pass_len);
            mv_hmac_sha1_update(&hmac, u, sizeof(u));
            mv_hmac_sha1_final(&hmac, u);
            for (k = 0; k < sizeof(t); k++)
                t[k] ^= u[k];
        }

        if (take > sizeof(t))
            take = sizeof(t);
        mv_memcpy(out + done, t, take);
        done += take;
        block++;

        mv_memset(u, 0, sizeof(u));
        mv_memset(t, 0, sizeof(t));
    }
    return MV_OK;
}

int mv_const_time_eq(const void *a, const void *b, size_t len)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0;
    size_t i;

    for (i = 0; i < len; i++)
        diff |= (uint8_t)(pa[i] ^ pb[i]);
    return diff == 0;
}
