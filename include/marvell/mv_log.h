/*
 * MarvellAirPort - logging abstraction.
 *
 * The portable core never calls printf or IOLog directly.  The kext installs
 * a sink that forwards to IOLog(); the host test target installs a sink that
 * records lines so tests can assert on them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_LOG_H
#define MARVELL_MV_LOG_H

#include "mv_types.h"

typedef enum mv_log_level {
    MV_LOG_ERROR = 0,
    MV_LOG_WARN = 1,
    MV_LOG_INFO = 2,
    MV_LOG_DEBUG = 3,
} mv_log_level_t;

typedef void (*mv_log_sink_fn)(void *ctx, mv_log_level_t level,
                               const char *message);

/* Replaces the sink.  Passing NULL restores the no-op sink. */
void mv_log_set_sink(mv_log_sink_fn fn, void *ctx);
void mv_log_set_level(mv_log_level_t level);
mv_log_level_t mv_log_get_level(void);

/* Formatted internal logging.  Uses a fixed stack buffer and never
 * allocates.  Output beyond MV_LOG_MAX_LINE is truncated. */
void mv_logf(mv_log_level_t level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

#define MV_LOGE(...) mv_logf(MV_LOG_ERROR, __VA_ARGS__)
#define MV_LOGW(...) mv_logf(MV_LOG_WARN, __VA_ARGS__)
#define MV_LOGI(...) mv_logf(MV_LOG_INFO, __VA_ARGS__)
#define MV_LOGD(...) mv_logf(MV_LOG_DEBUG, __VA_ARGS__)

#define MV_LOG_MAX_LINE 192

#endif /* MARVELL_MV_LOG_H */
