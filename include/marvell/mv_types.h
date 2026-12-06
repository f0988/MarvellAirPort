/*
 * MarvellAirPort - portable core types.
 *
 * This header is deliberately freestanding: it is compiled both by the
 * host-side unit tests (clang/gcc) and by the macOS kext target.  It must
 * never include IOKit or libkern headers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_TYPES_H
#define MARVELL_MV_TYPES_H

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
#define MV_EXTERN_C_BEGIN extern "C" {
#define MV_EXTERN_C_END }
#else
#define MV_EXTERN_C_BEGIN
#define MV_EXTERN_C_END
#endif

/* The kext target compiles with -fno-builtin and no libc; the host test
 * target has libc.  Only these two macros differ between the two. */
#if defined(MV_HOST_TEST)
#include <string.h>
#define mv_memcpy memcpy
#define mv_memset memset
#define mv_memcmp memcmp
#define mv_strlen strlen
#define mv_strcmp strcmp
#else
MV_EXTERN_C_BEGIN
void *mv_memcpy(void *dst, const void *src, size_t n);
void *mv_memset(void *dst, int c, size_t n);
int mv_memcmp(const void *a, const void *b, size_t n);
size_t mv_strlen(const char *s);
int mv_strcmp(const char *a, const char *b);
MV_EXTERN_C_END
#endif

#define MV_PACKED __attribute__((packed))
#define MV_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* Static assertion usable at file scope in both C99 and C++11. */
#define MV_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)

#if defined(__cplusplus)
#define MV_STATIC_ASSERT_CPP(cond, msg) static_assert(cond, msg)
#else
#define MV_STATIC_ASSERT_CPP(cond, msg) MV_STATIC_ASSERT(cond, msg)
#endif

/* Marvell firmware structures are little-endian on the wire regardless of
 * host CPU.  All multi-byte fields in this project go through these
 * accessors; no struct is ever cast directly onto DMA memory. */
static inline uint16_t mv_get_le16(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static inline uint32_t mv_get_le32(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline void mv_put_le16(void *p, uint16_t v)
{
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xff);
    b[1] = (uint8_t)((v >> 8) & 0xff);
}

static inline void mv_put_le32(void *p, uint32_t v)
{
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xff);
    b[1] = (uint8_t)((v >> 8) & 0xff);
    b[2] = (uint8_t)((v >> 16) & 0xff);
    b[3] = (uint8_t)((v >> 24) & 0xff);
}

static inline uint16_t mv_get_be16(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)(((uint16_t)b[0] << 8) | (uint16_t)b[1]);
}

static inline uint32_t mv_get_be32(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

/* Result codes.  Negative values are errors; MV_OK is zero.  These are
 * internal codes, never errno and never IOReturn. */
typedef enum mv_status {
    MV_OK = 0,
    MV_EINVAL = -1,      /* malformed argument / descriptor            */
    MV_ENOMEM = -2,      /* host allocation failure                    */
    MV_EIO = -3,         /* transport read/write failed                */
    MV_ETIMEDOUT = -4,   /* hardware handshake never completed         */
    MV_ENODEV = -5,      /* device vanished / not present              */
    MV_EBADMSG = -6,     /* firmware or MLAN frame failed validation   */
    MV_ENOSPC = -7,      /* caller-provided buffer too small           */
    MV_EAGAIN = -8,      /* ring full, retry later                     */
    MV_ENOTSUP = -9,     /* command not supported by this firmware     */
    MV_ESTATE = -10,     /* operation invalid in the current state     */
} mv_status_t;

const char *mv_status_name(int status);

#endif /* MARVELL_MV_TYPES_H */
