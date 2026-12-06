/*
 * MarvellAirPort - logging implementation.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_log.h"

#include <stdarg.h>

#ifdef MV_HOST_TEST
#include <stdio.h>
#else
/* Supplied by libkern in kernel space; declared here so the portable core
 * does not need to include libkern headers. */
extern int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
#endif

static mv_log_sink_fn g_sink;
static void *g_sink_ctx;
static mv_log_level_t g_level = MV_LOG_INFO;

void mv_log_set_sink(mv_log_sink_fn fn, void *ctx)
{
    g_sink = fn;
    g_sink_ctx = ctx;
}

void mv_log_set_level(mv_log_level_t level)
{
    g_level = level;
}

mv_log_level_t mv_log_get_level(void)
{
    return g_level;
}

void mv_logf(mv_log_level_t level, const char *fmt, ...)
{
    char line[MV_LOG_MAX_LINE];
    va_list ap;
    int n;

    if (!g_sink || level > g_level)
        return;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    if (n < 0)
        return;
    if ((size_t)n >= sizeof(line))
        line[sizeof(line) - 1] = '\0';

    g_sink(g_sink_ctx, level, line);
}
