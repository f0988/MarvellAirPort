/*
 * MarvellAirPort - tests for the logging abstraction and status names.
 *
 * These are the two modules every other module depends on for diagnostics, so
 * they are tested directly rather than through a caller: a level filter that
 * silently drops errors, or a truncation that leaves a buffer unterminated,
 * would make every later failure report wrong.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_log.h"
#include "marvell/mv_types.h"

#define CAPTURE_SIZE 512

static char g_captured[CAPTURE_SIZE];
static size_t g_captured_len;
static mv_log_level_t g_captured_level;
static unsigned g_captured_count;

static void capture_sink(void *ctx, mv_log_level_t level, const char *message)
{
    size_t i;

    (void)ctx;
    g_captured_count++;
    g_captured_level = level;

    for (i = 0; i + 1 < CAPTURE_SIZE && message[i] != '\0'; i++) {
        g_captured[i] = message[i];
    }
    g_captured[i] = '\0';
    g_captured_len = i;
}

static void reset_capture(void)
{
    g_captured[0] = '\0';
    g_captured_len = 0;
    g_captured_level = MV_LOG_ERROR;
    g_captured_count = 0;
}

TEST_CASE(log_formatting)
{
    static const char expected[] = "station: state=connected count=7";

    reset_capture();
    mv_log_set_level(MV_LOG_DEBUG);
    mv_log_set_sink(capture_sink, (void *)0x1234);

    MV_LOGI("station: state=%s count=%u", "connected", (unsigned)7);

    CHECK_EQ(g_captured_count, (unsigned)1);
    CHECK_EQ((int)g_captured_level, (int)MV_LOG_INFO);
    CHECK_EQ(g_captured_len, mv_strlen(expected));
    CHECK_MEM(g_captured, expected, sizeof(expected) - 1);
    mv_log_set_sink(NULL, NULL);
}

TEST_CASE(log_level_filter)
{
    reset_capture();
    mv_log_set_level(MV_LOG_WARN);
    mv_log_set_sink(capture_sink, (void *)0x1234);

    MV_LOGI("dropped");
    MV_LOGD("dropped too");
    CHECK_EQ(g_captured_count, (unsigned)0);

    MV_LOGW("kept: %d", 3);
    CHECK_EQ(g_captured_count, (unsigned)1);
    CHECK_EQ((int)g_captured_level, (int)MV_LOG_WARN);
    CHECK_MEM(g_captured, "kept: 3", (size_t)7);

    MV_LOGE("errors always pass");
    CHECK_EQ(g_captured_count, (unsigned)2);

    CHECK_EQ((int)mv_log_get_level(), (int)MV_LOG_WARN);
    mv_log_set_sink(NULL, NULL);
    mv_log_set_level(MV_LOG_INFO);
}

TEST_CASE(log_truncation)
{
    char big[151];
    size_t i;

    /* Two 150-character strings: 300 characters into a 192-byte buffer. */
    for (i = 0; i + 1 < sizeof(big); i++) {
        big[i] = 'x';
    }
    big[sizeof(big) - 1] = '\0';

    reset_capture();
    mv_log_set_level(MV_LOG_INFO);
    mv_log_set_sink(capture_sink, (void *)0x1234);

    mv_logf(MV_LOG_INFO, "%s%s", big, big);

    CHECK_EQ(g_captured_count, (unsigned)1);
    /* vsnprintf keeps at most MV_LOG_MAX_LINE-1 characters plus its NUL. */
    CHECK_EQ(g_captured_len, (size_t)(MV_LOG_MAX_LINE - 1));
    CHECK_EQ(g_captured[g_captured_len], '\0');
    CHECK_EQ(g_captured[0], 'x');
    mv_log_set_sink(NULL, NULL);
}

TEST_CASE(log_without_sink)
{
    /* The core logs before any platform sink is installed; that must be silent
     * rather than a call through a null pointer. */
    reset_capture();
    mv_log_set_sink(NULL, NULL);
    MV_LOGE("nobody is listening %d", 1);
    MV_LOGI("still nobody");
    CHECK_EQ(g_captured_count, (unsigned)0);
}

TEST_CASE(status_names)
{
    static const int codes[] = {
        MV_OK, MV_EINVAL, MV_ENOMEM, MV_EIO, MV_ETIMEDOUT, MV_ENODEV,
        MV_EBADMSG, MV_ENOSPC, MV_EAGAIN, MV_ENOTSUP, MV_ESTATE,
    };
    size_t i;
    const char *name;

    for (i = 0; i < MV_ARRAY_SIZE(codes); i++) {
        name = mv_status_name(codes[i]);
        CHECK(name != NULL);
        CHECK(mv_strlen(name) > (size_t)0);
        CHECK(!(name[0] >= '0' && name[0] <= '9'));
    }

    /* Unknown codes must still name something: a numeric fallback is fine, a
     * null dereference in a panic path is not. */
    name = mv_status_name(-1234);
    CHECK(name != NULL);
    CHECK(mv_strlen(name) > (size_t)0);
}
