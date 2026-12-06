/*
 * MarvellAirPort - cryptographic primitives needed by WPA2-PSK.
 *
 * Scope is deliberately narrow: AES-128 in both directions (CCMP's CTR mode
 * needs only encryption, but the 4-way handshake's GTK is delivered wrapped
 * per RFC 3394, which needs the inverse cipher), SHA-1, HMAC-SHA1, the
 * 802.11i PRF used to derive PTK/GTK from the PMK, RFC 3394 key unwrap and
 * PBKDF2-SHA1 for the WPA2 passphrase -> PMK mapping.
 *
 * All of it is portable C with no allocation and no dependency on the
 * kernel, so it runs under host tests as well as in the kext.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MV_CRYPTO_H
#define MV_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#include "marvell/mv_types.h"

#define MV_AES_KEY_LEN      16
#define MV_AES_BLOCK_LEN    16
#define MV_SHA1_DIGEST_LEN  20
#define MV_SHA1_BLOCK_LEN   64

/* Expanded AES-128 key: 11 round keys of 16 bytes. */
typedef struct {
    uint32_t rk[44];
} mv_aes128_t;

int  mv_aes128_setkey(mv_aes128_t *ctx, const uint8_t key[MV_AES_KEY_LEN]);
void mv_aes128_encrypt_block(const mv_aes128_t *ctx,
                             const uint8_t in[MV_AES_BLOCK_LEN],
                             uint8_t out[MV_AES_BLOCK_LEN]);

/*
 * AES-128 inverse cipher (FIPS-197 section 5.3).  Needed only by
 * mv_aes_unwrap_key(); CCMP itself is CTR mode and never decrypts a block.
 */
void mv_aes128_decrypt_block(const mv_aes128_t *ctx,
                             const uint8_t in[MV_AES_BLOCK_LEN],
                             uint8_t out[MV_AES_BLOCK_LEN]);

typedef struct {
    uint32_t h[5];
    uint64_t total;                 /* bytes absorbed so far */
    uint8_t  buf[MV_SHA1_BLOCK_LEN];
    uint32_t buf_len;
} mv_sha1_ctx;

void mv_sha1_init(mv_sha1_ctx *ctx);
void mv_sha1_update(mv_sha1_ctx *ctx, const void *data, size_t len);
void mv_sha1_final(mv_sha1_ctx *ctx, uint8_t out[MV_SHA1_DIGEST_LEN]);

void mv_hmac_sha1(const void *key, size_t key_len,
                  const void *data, size_t data_len,
                  uint8_t out[MV_SHA1_DIGEST_LEN]);

/* Streaming HMAC, needed by the PRF which feeds several disjoint buffers. */
typedef struct {
    mv_sha1_ctx inner;
    mv_sha1_ctx outer;
} mv_hmac_sha1_ctx;

void mv_hmac_sha1_init(mv_hmac_sha1_ctx *ctx, const void *key, size_t key_len);
void mv_hmac_sha1_update(mv_hmac_sha1_ctx *ctx, const void *data, size_t len);
void mv_hmac_sha1_final(mv_hmac_sha1_ctx *ctx, uint8_t out[MV_SHA1_DIGEST_LEN]);

/*
 * 802.11i key derivation: PRF-n(K, "label", data) for n = out_len bytes.
 * out_len must be <= 512.  Returns 0 on success, negative on bad arguments.
 */
int mv_wpa2_prf(const uint8_t *key, size_t key_len,
                const char *label, const uint8_t *data, size_t data_len,
                uint8_t *out, size_t out_len);

/*
 * RFC 3394 AES Key Wrap unwrap, with the default 6-byte AIV
 * A6A6A6A6A6A6A6A6 (RFC 3394 section 2.2.3.1).  This is exactly what an
 * RSN EAPOL-Key message 3 carries when the Encrypted Key Data bit is set:
 * AES-WRAP(KEK, GTK KDE) (IEEE 802.11-2016 12.7.2).
 *
 * wrapped_len must be >= 24 and a multiple of 8 (RFC 3394 section 2.2.2:
 * n >= 2 64-bit blocks).  On a recovered-AIV mismatch the output buffer is
 * zeroed and MV_EBADMSG is returned.  out_cap must be >= wrapped_len - 8.
 */
mv_status_t mv_aes_unwrap_key(const uint8_t kek[MV_AES_KEY_LEN],
                              const uint8_t *wrapped, size_t wrapped_len,
                              uint8_t *out, size_t out_cap, size_t *out_len);

/*
 * PBKDF2 with HMAC-SHA1 as the PRF (RFC 8018 section 5.2, RFC 6070 test
 * vectors), used for the WPA2 passphrase -> PMK mapping with c = 4096 and
 * dkLen = 32 (IEEE 802.11-2016 12.7.1.2).
 *
 * Uses the streaming HMAC context, so it neither allocates nor buffers the
 * whole U1 || U2 || ... chain.  iterations == 0 is rejected with MV_EINVAL.
 */
mv_status_t mv_pbkdf2_sha1(const uint8_t *pass, size_t pass_len,
                           const uint8_t *salt, size_t salt_len,
                           uint32_t iterations,
                           uint8_t *out, size_t out_len);

/* Constant-time equality for MIC/PMK comparisons. */
int mv_const_time_eq(const void *a, const void *b, size_t len);

#endif /* MV_CRYPTO_H */
