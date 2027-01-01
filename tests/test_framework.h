#ifndef PLAYDEN_TEST_FRAMEWORK_H
#define PLAYDEN_TEST_FRAMEWORK_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_tests_run = 0;
static int g_tests_failed = 0;
static int g_current_failed = 0;

#define TEST_ASSERT(cond)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "  [FAIL] %s:%d: assertion failed: %s\n",          \
                    __FILE__, __LINE__, #cond);                                \
            g_current_failed = 1;                                              \
            return;                                                            \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_EQ_INT(expected, actual)                                   \
    do {                                                                       \
        long long _e = (long long)(expected);                                  \
        long long _a = (long long)(actual);                                    \
        if (_e != _a) {                                                        \
            fprintf(stderr,                                                    \
                    "  [FAIL] %s:%d: expected %lld, got %lld (%s vs %s)\n",    \
                    __FILE__, __LINE__, _e, _a, #expected, #actual);           \
            g_current_failed = 1;                                              \
            return;                                                            \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_EQ_STR(expected, actual)                                   \
    do {                                                                       \
        const char *_e = (expected);                                           \
        const char *_a = (actual);                                             \
        if (!_e || !_a || strcmp(_e, _a) != 0) {                               \
            fprintf(stderr, "  [FAIL] %s:%d: expected '%s', got '%s'\n",       \
                    __FILE__, __LINE__, _e ? _e : "(null)", _a ? _a : "(null)"); \
            g_current_failed = 1;                                              \
            return;                                                            \
        }                                                                      \
    } while (0)

#define RUN_TEST(fn)                                                           \
    do {                                                                       \
        g_tests_run++;                                                         \
        g_current_failed = 0;                                                  \
        printf("[RUN ] %s\n", #fn);                                            \
        fn();                                                                  \
        if (g_current_failed) {                                                \
            g_tests_failed++;                                                  \
            printf("[FAIL] %s\n", #fn);                                        \
        } else {                                                               \
            printf("[PASS] %s\n", #fn);                                        \
        }                                                                      \
    } while (0)

#define TEST_SUMMARY()                                                         \
    do {                                                                       \
        printf("\n=== Test Summary: %d/%d passed ===\n",                       \
               g_tests_run - g_tests_failed, g_tests_run);                     \
        return (g_tests_failed == 0) ? 0 : 1;                                  \
    } while (0)

#endif /* PLAYDEN_TEST_FRAMEWORK_H */
