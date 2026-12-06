/*
 * MarvellAirPort - status names.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_types.h"

const char *mv_status_name(int status)
{
    switch (status) {
    case MV_OK:        return "ok";
    case MV_EINVAL:    return "invalid-argument";
    case MV_ENOMEM:    return "out-of-memory";
    case MV_EIO:       return "io-error";
    case MV_ETIMEDOUT: return "timeout";
    case MV_ENODEV:    return "no-device";
    case MV_EBADMSG:   return "bad-message";
    case MV_ENOSPC:    return "buffer-too-small";
    case MV_EAGAIN:    return "try-again";
    case MV_ENOTSUP:   return "not-supported";
    case MV_ESTATE:    return "bad-state";
    default:           return "unknown";
    }
}
