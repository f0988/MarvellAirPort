/*
 * AES-128, forward and inverse cipher.
 *
 * CCMP encrypts and decrypts with CTR mode, which only ever needs the AES
 * forward transform.  The inverse cipher exists solely to unwrap the GTK
 * from EAPOL-Key message 3 (RFC 3394 AES Key Wrap, section 2.2.3.1).
 *
 * The S-box is generated from its algebraic definition (multiplicative
 * inverse in GF(2^8) followed by the affine transform) instead of being
 * transcribed from a table, which removes a whole class of typo bugs; the
 * inverse S-box is then just the reverse mapping.  The FIPS-197 known-answer
 * tests in tests/test_crypto.c and tests/test_wpa.c fail loudly if the
 * generation is wrong.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_crypto.h"
#include "marvell/mv_types.h"

static uint8_t sbox[256];
static uint8_t inv_sbox[256];
static int tables_ready;

static uint8_t gf_mul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    int i;

    for (i = 0; i < 8; i++) {
        if (b & 1)
            p ^= a;
        b >>= 1;
        /* multiply a by x modulo x^8 + x^4 + x^3 + x + 1 */
        a = (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0x00));
    }
    return p;
}

static uint8_t gf_pow(uint8_t a, unsigned n)
{
    uint8_t r = 1;

    while (n) {
        if (n & 1)
            r = gf_mul(r, a);
        a = gf_mul(a, a);
        n >>= 1;
    }
    return r;
}

static uint8_t rotl8(uint8_t v, int n)
{
    return (uint8_t)((v << n) | (v >> (8 - n)));
}

/* Idempotent: concurrent first callers write identical bytes. */
static void build_tables(void)
{
    int i;

    if (tables_ready)
        return;
    for (i = 0; i < 256; i++) {
        uint8_t inv = (i == 0) ? 0 : gf_pow((uint8_t)i, 254);
        uint8_t s = (uint8_t)(inv ^ rotl8(inv, 1) ^ rotl8(inv, 2) ^
                              rotl8(inv, 3) ^ rotl8(inv, 4) ^ 0x63);

        sbox[i] = s;
        inv_sbox[s] = (uint8_t)i;
    }
    tables_ready = 1;
}

static uint32_t sub_word(uint32_t w)
{
    return ((uint32_t)sbox[(w >> 24) & 0xff] << 24) |
           ((uint32_t)sbox[(w >> 16) & 0xff] << 16) |
           ((uint32_t)sbox[(w >> 8) & 0xff] << 8) |
           (uint32_t)sbox[w & 0xff];
}

static uint32_t rot_word(uint32_t w)
{
    return (w << 8) | (w >> 24);
}

int mv_aes128_setkey(mv_aes128_t *ctx, const uint8_t key[MV_AES_KEY_LEN])
{
    static const uint8_t rcon[11] = { 0x00, 0x01, 0x02, 0x04, 0x08,
                                      0x10, 0x20, 0x40, 0x80, 0x1b, 0x36 };
    int i;

    if (!ctx || !key)
        return MV_EINVAL;
    build_tables();

    for (i = 0; i < 4; i++)
        ctx->rk[i] = ((uint32_t)key[i * 4] << 24) |
                     ((uint32_t)key[i * 4 + 1] << 16) |
                     ((uint32_t)key[i * 4 + 2] << 8) |
                     (uint32_t)key[i * 4 + 3];

    for (i = 4; i < 44; i++) {
        uint32_t t = ctx->rk[i - 1];

        if (i % 4 == 0)
            t = sub_word(rot_word(t)) ^ ((uint32_t)rcon[i / 4] << 24);
        ctx->rk[i] = ctx->rk[i - 4] ^ t;
    }
    return MV_OK;
}

static void add_round_key(uint8_t state[16], const uint32_t *rk)
{
    int c;

    for (c = 0; c < 4; c++) {
        uint32_t w = rk[c];

        state[4 * c + 0] ^= (uint8_t)(w >> 24);
        state[4 * c + 1] ^= (uint8_t)(w >> 16);
        state[4 * c + 2] ^= (uint8_t)(w >> 8);
        state[4 * c + 3] ^= (uint8_t)(w);
    }
}

static void sub_bytes(uint8_t state[16])
{
    int i;

    for (i = 0; i < 16; i++)
        state[i] = sbox[state[i]];
}

static void shift_rows(uint8_t state[16])
{
    uint8_t t[16];
    int c, r;

    /* state[4c + r]; output row r of column c comes from column (c + r) % 4.
     * Beware: the four bytes of an output *column* come from four different
     * input columns, so a column cannot be copied as a contiguous run. */
    for (c = 0; c < 4; c++)
        for (r = 0; r < 4; r++)
            t[4 * c + r] = state[4 * ((c + r) & 3) + r];
    mv_memcpy(state, t, 16);
}

static void mix_columns(uint8_t state[16])
{
    int c;

    for (c = 0; c < 4; c++) {
        uint8_t *s = state + 4 * c;
        uint8_t a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3];

        s[0] = (uint8_t)(gf_mul(a0, 2) ^ gf_mul(a1, 3) ^ a2 ^ a3);
        s[1] = (uint8_t)(a0 ^ gf_mul(a1, 2) ^ gf_mul(a2, 3) ^ a3);
        s[2] = (uint8_t)(a0 ^ a1 ^ gf_mul(a2, 2) ^ gf_mul(a3, 3));
        s[3] = (uint8_t)(gf_mul(a0, 3) ^ a1 ^ a2 ^ gf_mul(a3, 2));
    }
}

void mv_aes128_encrypt_block(const mv_aes128_t *ctx,
                             const uint8_t in[MV_AES_BLOCK_LEN],
                             uint8_t out[MV_AES_BLOCK_LEN])
{
    uint8_t state[16];
    int round;

    if (!ctx || !in || !out)
        return;
    build_tables();

    mv_memcpy(state, in, 16);
    add_round_key(state, &ctx->rk[0]);

    for (round = 1; round < 10; round++) {
        sub_bytes(state);
        shift_rows(state);
        mix_columns(state);
        add_round_key(state, &ctx->rk[round * 4]);
    }
    sub_bytes(state);
    shift_rows(state);
    add_round_key(state, &ctx->rk[40]);

    mv_memcpy(out, state, 16);
    mv_memset(state, 0, sizeof(state));
}

/* Inverse cipher pieces, FIPS-197 sections 5.3.2/5.3.3. */

static void inv_sub_bytes(uint8_t state[16])
{
    int i;

    for (i = 0; i < 16; i++)
        state[i] = inv_sbox[state[i]];
}

static void inv_shift_rows(uint8_t state[16])
{
    uint8_t t[16];
    int c, r;

    /* Inverse of shift_rows(): row r shifts right by r, i.e. output column c
     * comes from column (c - r) mod 4. */
    for (c = 0; c < 4; c++)
        for (r = 0; r < 4; r++)
            t[4 * c + r] = state[4 * (((c + 4) - r) & 3) + r];
    mv_memcpy(state, t, 16);
}

static void inv_mix_columns(uint8_t state[16])
{
    int c;

    for (c = 0; c < 4; c++) {
        uint8_t *s = state + 4 * c;
        uint8_t a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3];

        s[0] = (uint8_t)(gf_mul(a0, 14) ^ gf_mul(a1, 11) ^
                         gf_mul(a2, 13) ^ gf_mul(a3, 9));
        s[1] = (uint8_t)(gf_mul(a0, 9) ^ gf_mul(a1, 14) ^
                         gf_mul(a2, 11) ^ gf_mul(a3, 13));
        s[2] = (uint8_t)(gf_mul(a0, 13) ^ gf_mul(a1, 9) ^
                         gf_mul(a2, 14) ^ gf_mul(a3, 11));
        s[3] = (uint8_t)(gf_mul(a0, 11) ^ gf_mul(a1, 13) ^
                         gf_mul(a2, 9) ^ gf_mul(a3, 14));
    }
}

void mv_aes128_decrypt_block(const mv_aes128_t *ctx,
                             const uint8_t in[MV_AES_BLOCK_LEN],
                             uint8_t out[MV_AES_BLOCK_LEN])
{
    uint8_t state[16];
    int round;

    if (!ctx || !in || !out)
        return;
    build_tables();

    mv_memcpy(state, in, 16);
    add_round_key(state, &ctx->rk[40]);

    /* FIPS-197 section 5.3: InvShiftRows, InvSubBytes, AddRoundKey,
     * InvMixColumns for rounds 9..1, then the final three steps. */
    for (round = 9; round > 0; round--) {
        inv_shift_rows(state);
        inv_sub_bytes(state);
        add_round_key(state, &ctx->rk[round * 4]);
        inv_mix_columns(state);
    }
    inv_shift_rows(state);
    inv_sub_bytes(state);
    add_round_key(state, &ctx->rk[0]);

    mv_memcpy(out, state, 16);
    mv_memset(state, 0, sizeof(state));
}

mv_status_t mv_aes_unwrap_key(const uint8_t kek[MV_AES_KEY_LEN],
                              const uint8_t *wrapped, size_t wrapped_len,
                              uint8_t *out, size_t out_cap, size_t *out_len)
{
    /* RFC 3394 section 2.2.3.1: default AIV for KekAES128. */
    static const uint8_t aiv[8] = { 0xa6, 0xa6, 0xa6, 0xa6,
                                    0xa6, 0xa6, 0xa6, 0xa6 };
    mv_aes128_t aes;
    uint8_t a[8];
    uint8_t block[16];
    size_t n, i;
    int j;

    if (!kek || !wrapped || !out || !out_len)
        return MV_EINVAL;
    *out_len = 0;
    /* RFC 3394 section 2.2.2: n >= 2 blocks of 64 bits, i.e. the wrapped
     * form is 24 bytes at minimum and always a multiple of 8. */
    if (wrapped_len < 24 || (wrapped_len % 8) != 0)
        return MV_EINVAL;
    n = wrapped_len / 8 - 1;
    if (out_cap < n * 8)
        return MV_ENOSPC;

    if (mv_aes128_setkey(&aes, kek) != MV_OK)
        return MV_EINVAL;

    mv_memcpy(a, wrapped, 8);
    mv_memcpy(out, wrapped + 8, n * 8);

    /* RFC 3394 section 2.2.2 (unwrap): for j = 5 down to 0, for i = n down
     * to 1, B = AES-1(K, (A ^ t) | R[i]), t = (n * j) + i, where A and t are
     * 64-bit big-endian values. */
    for (j = 5; j >= 0; j--) {
        for (i = n; i >= 1; i--) {
            uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;
            size_t k;

            /* The XOR with t is applied to A before the inverse cipher. */
            for (k = 0; k < 8; k++)
                block[k] = (uint8_t)(a[k] ^ (uint8_t)(t >> (56 - 8 * k)));
            mv_memcpy(block + 8, out + (i - 1) * 8, 8);
            mv_aes128_decrypt_block(&aes, block, block);
            mv_memcpy(a, block, 8);
            mv_memcpy(out + (i - 1) * 8, block + 8, 8);
        }
    }

    if (!mv_const_time_eq(a, aiv, sizeof(aiv))) {
        /* Integrity check failed (RFC 3394 section 2.2.3): the KEK is wrong
         * or the ciphertext was corrupted.  Never hand back plaintext. */
        mv_memset(out, 0, n * 8);
        mv_memset(&aes, 0, sizeof(aes));
        mv_memset(block, 0, sizeof(block));
        return MV_EBADMSG;
    }

    *out_len = n * 8;
    mv_memset(a, 0, sizeof(a));
    mv_memset(&aes, 0, sizeof(aes));
    mv_memset(block, 0, sizeof(block));
    return MV_OK;
}
