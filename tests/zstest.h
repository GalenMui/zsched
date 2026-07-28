/*
 * zsched — minimal test harness.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Deliberately tiny and dependency-free: the tests must run identically on the
 * x86 host and (later) on an armv7 board where installing a framework is
 * inconvenient.
 */

#ifndef ZSCHED_ZSTEST_H
#define ZSCHED_ZSTEST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int zst_failures;
static int zst_checks;
static const char *zst_current;

#define ZST_CASE(name) \
    static void name(void); \
    static void run_##name(void) { \
        zst_current = #name; \
        printf("  %-44s", #name); \
        fflush(stdout); \
        { \
            int before = zst_failures; \
            name(); \
            printf("%s\n", zst_failures == before ? "ok" : "FAIL"); \
        } \
    } \
    static void name(void)

#define ZST_RUN(name) run_##name()

#define ZST_CHECK(cond) \
    do { \
        zst_checks++; \
        if (!(cond)) { \
            zst_failures++; \
            printf("\n    FAIL %s:%d in %s: %s\n", __FILE__, __LINE__, \
                   zst_current, #cond); \
        } \
    } while (0)

#define ZST_CHECK_EQ_I(a, b) \
    do { \
        long long va_ = (long long)(a); \
        long long vb_ = (long long)(b); \
        zst_checks++; \
        if (va_ != vb_) { \
            zst_failures++; \
            printf("\n    FAIL %s:%d in %s: %s == %s (%lld != %lld)\n", \
                   __FILE__, __LINE__, zst_current, #a, #b, va_, vb_); \
        } \
    } while (0)

#define ZST_CHECK_EQ_STR(a, b) \
    do { \
        const char *va_ = (a); \
        const char *vb_ = (b); \
        zst_checks++; \
        if (va_ == NULL || vb_ == NULL || strcmp(va_, vb_) != 0) { \
            zst_failures++; \
            printf("\n    FAIL %s:%d in %s: \"%s\" != \"%s\"\n", __FILE__, \
                   __LINE__, zst_current, va_ ? va_ : "(null)", \
                   vb_ ? vb_ : "(null)"); \
        } \
    } while (0)

#define ZST_CHECK_OK(expr) \
    do { \
        zs_status_t st_ = (expr); \
        zst_checks++; \
        if (st_ != ZS_OK) { \
            zst_failures++; \
            printf("\n    FAIL %s:%d in %s: %s -> %s\n", __FILE__, __LINE__, \
                   zst_current, #expr, zs_status_string(st_)); \
        } \
    } while (0)

#define ZST_SUITE_BEGIN(title) printf("[%s]\n", title)

#define ZST_SUITE_END() \
    do { \
        printf("  %d checks, %d failure(s)\n", zst_checks, zst_failures); \
        return zst_failures == 0 ? 0 : 1; \
    } while (0)

#endif /* ZSCHED_ZSTEST_H */
