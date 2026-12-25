/*
 * test_rgb_report.c — M2 RGB 验证报告行格式化主机单测（gcc，无 HAL/RTOS）。
 * 覆盖：正常字段/最坏长度上界/截断不越界/NULL 约定/cap 0 与 1。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "rgb_report.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do \
    { \
        g_checks++; \
        if (!(cond)) \
        { \
            g_failures++; \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

static void test_normal(void)
{
    rgb_report_t r;
    char buf[RGB_REPORT_LINE_MAX];
    const char *expect = "RGB r=1 g=0 b=1 n=7\r\n";
    size_t len;

    r.r = 1U;
    r.g = 0U;
    r.b = 1U;
    r.n = 7U;

    memset(buf, 0x5A, sizeof(buf));
    len = rgb_report_format(buf, sizeof(buf), &r);
    CHECK(len == strlen(expect));
    CHECK(strcmp(buf, expect) == 0);
    CHECK(len < sizeof(buf));
}

static void test_extremes(void)
{
    rgb_report_t r;
    char buf[RGB_REPORT_LINE_MAX];
    size_t len;

    r.r = 1U;
    r.g = 1U;
    r.b = 1U;
    r.n = 4294967295UL;

    memset(buf, 0, sizeof(buf));
    len = rgb_report_format(buf, sizeof(buf), &r);
    CHECK(strcmp(buf, "RGB r=1 g=1 b=1 n=4294967295\r\n") == 0);
    CHECK(len == strlen(buf));
    CHECK(len <= RGB_REPORT_LINE_MAX - 1U);
}

static void test_truncation_and_null(void)
{
    rgb_report_t r;
    char small[6];
    char guard[12];
    size_t len;
    size_t i;

    r.r = 0U;
    r.g = 1U;
    r.b = 0U;
    r.n = 12345U;

    memset(guard, 0x5A, sizeof(guard));
    len = rgb_report_format(guard, 4U, &r);
    CHECK(len > 4U);
    CHECK(guard[3] == '\0');
    for (i = 4U; i < sizeof(guard); i++)
    {
        CHECK(guard[i] == (char)0x5A);
    }

    memset(small, 0x5A, sizeof(small));
    len = rgb_report_format(small, sizeof(small), &r);
    CHECK(len == strlen("RGB r=0 g=1 b=0 n=12345\r\n"));
    CHECK(small[sizeof(small) - 1U] == '\0');

    CHECK(rgb_report_format(small, sizeof(small), NULL) == 0U);
    CHECK(small[0] == '\0');
    CHECK(rgb_report_format(NULL, 0U, &r) == len);
}

static void test_cap_zero_and_one(void)
{
    rgb_report_t r;
    char one = 0x5A;
    char two[2] = { 0x5A, 0x5A };

    r.r = 0U;
    r.g = 0U;
    r.b = 0U;
    r.n = 1U;

    CHECK(rgb_report_format(&one, 0U, &r) > 0U);
    CHECK(one == 0x5A);
    CHECK(rgb_report_format(two, 1U, &r) > 0U);
    CHECK(two[0] == '\0');
    CHECK(two[1] == 0x5A);
}

int main(void)
{
    test_normal();
    test_extremes();
    test_truncation_and_null();
    test_cap_zero_and_one();

    if (g_failures == 0)
    {
        printf("rgb_report %d/%d PASS\n", g_checks, g_checks);
        return 0;
    }
    printf("rgb_report %d/%d FAIL\n", g_checks - g_failures, g_checks);
    return 1;
}
