/*
 * Minimal host-side test harness.  No external dependency: the whole project
 * must build in a bare container with only a C compiler.
 *
 * One translation unit owns the counters (test_main.c); every other test
 * file only includes this header and defines TEST_CASE bodies.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MV_TEST_H
#define MV_TEST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int mv_test_failures;
extern int mv_test_checks;
extern const char *mv_test_current;

/*
 * Defines a test function with external linkage so test_main.c can run it.
 * The redundant-looking prototype is what silences -Wmissing-prototypes for
 * every test file without repeating TEST_DECL lines.
 */
#define TEST_CASE(name)                                                       \
    void test_##name(void);                                                   \
    void test_##name(void)

/* Declares a test implemented in another translation unit. */
#define TEST_DECL(name) void test_##name(void)

int mv_test_run(void (*fn)(void), const char *name);

#define RUN(name) mv_test_run(test_##name, #name)

#define CHECK(cond)                                                           \
    do {                                                                      \
        mv_test_checks++;                                                     \
        if (!(cond)) {                                                        \
            mv_test_failures++;                                               \
            printf("  %s:%d: CHECK(%s) failed in %s\n", __FILE__, __LINE__,   \
                   #cond, mv_test_current);                                   \
        }                                                                     \
    } while (0)

#define CHECK_EQ(actual, expected)                                            \
    do {                                                                      \
        long long a_ = (long long)(actual);                                   \
        long long e_ = (long long)(expected);                                 \
        mv_test_checks++;                                                     \
        if (a_ != e_) {                                                       \
            mv_test_failures++;                                               \
            printf("  %s:%d: CHECK_EQ(%s, %s): got %lld, want %lld\n",        \
                   __FILE__, __LINE__, #actual, #expected, a_, e_);           \
        }                                                                     \
    } while (0)

#define CHECK_MEM(actual, expected, len)                                      \
    do {                                                                      \
        mv_test_checks++;                                                     \
        if (memcmp((actual), (expected), (len)) != 0) {                       \
            mv_test_failures++;                                               \
            printf("  %s:%d: CHECK_MEM(%s) differs over %zu bytes\n",         \
                   __FILE__, __LINE__, #actual, (size_t)(len));               \
        }                                                                     \
    } while (0)

int mv_test_summary(void);

#endif /* MV_TEST_H */
