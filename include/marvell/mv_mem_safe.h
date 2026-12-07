/*
 * MarvellAirPort - 安全内存操作包装器
 *
 * 在关键路径添加边界检查,防止缓冲区溢出。
 * 这些函数在 DEBUG 构建中启用,生产环境可选择性使用。
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_MEM_SAFE_H
#define MARVELL_MV_MEM_SAFE_H

#include "marvell/mv_types.h"

/*
 * 安全的内存拷贝,带边界检查
 * 
 * @param dst       目标缓冲区
 * @param dst_size  目标缓冲区大小
 * @param src       源数据
 * @param n         要拷贝的字节数
 * @return          MV_OK 成功, MV_EINVAL 参数无效, MV_ENOSPC 目标缓冲区太小
 *
 * 与 mv_memcpy 不同,此函数会验证:
 * 1. dst 和 src 都不为 NULL
 * 2. n 不超过 dst_size
 * 3. 不会发生缓冲区溢出
 */
static inline mv_status_t mv_memcpy_safe(void *dst, size_t dst_size,
                                          const void *src, size_t n)
{
    if (!dst || !src)
        return MV_EINVAL;
    if (n > dst_size)
        return MV_ENOSPC;
    if (n == 0)
        return MV_OK;
    
    mv_memcpy(dst, src, n);
    return MV_OK;
}

/*
 * 安全的内存设置,带边界检查
 */
static inline mv_status_t mv_memset_safe(void *dst, size_t dst_size,
                                          int c, size_t n)
{
    if (!dst)
        return MV_EINVAL;
    if (n > dst_size)
        return MV_ENOSPC;
    if (n == 0)
        return MV_OK;
    
    mv_memset(dst, c, n);
    return MV_OK;
}

/*
 * 安全的字符串长度计算,带最大长度限制
 * 防止在非零终止字符串上无限循环
 *
 * @param s         字符串
 * @param maxlen    最大扫描长度
 * @return          字符串长度,如果达到 maxlen 则返回 maxlen
 */
static inline size_t mv_strnlen(const char *s, size_t maxlen)
{
    size_t n = 0;
    
    if (!s)
        return 0;
    
    while (n < maxlen && s[n])
        n++;
    return n;
}

/*
 * 安全的字符串拷贝,保证零终止
 *
 * @param dst       目标缓冲区
 * @param dst_size  目标缓冲区大小 (包括零终止符)
 * @param src       源字符串
 * @return          MV_OK 成功, MV_EINVAL 参数无效, MV_ENOSPC 目标缓冲区太小
 *
 * 与 strncpy 不同:
 * - 总是添加零终止符
 * - 如果源字符串被截断,返回 MV_ENOSPC
 */
static inline mv_status_t mv_strcpy_safe(char *dst, size_t dst_size,
                                          const char *src)
{
    size_t src_len;
    
    if (!dst || !src || dst_size == 0)
        return MV_EINVAL;
    
    src_len = mv_strnlen(src, dst_size);
    if (src_len >= dst_size) {
        /* 源字符串太长,拷贝前 dst_size-1 个字符并零终止 */
        if (dst_size > 0) {
            mv_memcpy(dst, src, dst_size - 1);
            dst[dst_size - 1] = '\0';
        }
        return MV_ENOSPC;
    }
    
    mv_memcpy(dst, src, src_len + 1);  /* 包括零终止符 */
    return MV_OK;
}

/*
 * 安全的缓冲区比较,恒定时间版本
 * 防止时序攻击,用于密码学比较
 *
 * @param a     第一个缓冲区
 * @param b     第二个缓冲区
 * @param n     要比较的字节数
 * @return      1 如果相等, 0 如果不等或参数无效
 *
 * 注意: 即使发现不匹配,也会扫描全部 n 字节
 */
static inline int mv_memcmp_const_time(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0;
    size_t i;
    
    if (!a || !b)
        return 0;
    
    for (i = 0; i < n; i++)
        diff |= pa[i] ^ pb[i];
    
    return diff == 0;
}

/*
 * 安全的零化操作,防止编译器优化掉
 * 用于清除敏感数据 (密钥、密码等)
 *
 * @param ptr   要零化的缓冲区
 * @param len   缓冲区长度
 */
static inline void mv_memzero_explicit(void *ptr, size_t len)
{
    if (!ptr || len == 0)
        return;
    
    /*
     * volatile 防止编译器优化掉这个操作
     * 一些平台可能有更好的实现 (如 explicit_bzero)
     */
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    size_t i;
    
    for (i = 0; i < len; i++)
        p[i] = 0;
}

#endif /* MARVELL_MV_MEM_SAFE_H */
