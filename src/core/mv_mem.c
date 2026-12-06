/*
 * MarvellAirPort - freestanding memory helpers.
 *
 * The kext target is compiled with -fno-builtin and must not link libc, so
 * the few routines used anywhere in the portable core live here.  Under
 * MV_HOST_TEST these are not compiled at all (mv_types.h maps them to libc).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_types.h"

#ifndef MV_HOST_TEST

void *mv_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (n--)
        *d++ = *s++;
    return dst;
}

void *mv_memset(void *dst, int c, size_t n)
{
    uint8_t *d = (uint8_t *)dst;

    while (n--)
        *d++ = (uint8_t)c;
    return dst;
}

int mv_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;

    while (n--) {
        if (*pa != *pb)
            return (int)*pa - (int)*pb;
        pa++;
        pb++;
    }
    return 0;
}

size_t mv_strlen(const char *s)
{
    size_t n = 0;

    while (s[n])
        n++;
    return n;
}

int mv_strcmp(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

#endif /* !MV_HOST_TEST */
