/*
 * test_hall_report.c — M2 霍尔验证报告行格式化主机单元测试（gcc，无 HAL/RTOS）。
 * 覆盖：正常字段/十进制/最坏长度上界/截断不越界/NULL 约定/cap 0 与 1。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "hall_report.h"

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
    hall_report_t r;
    char buf[HALL_REPORT_LINE_MAX];
    const char *expect = "H raw=1 near=0 state=2 age=1234 ev=1 n=7\r\n";
    size_t len;

    r.raw = 1U;
    r.near = 0U;
    r.state = 2U;
    r.ev = 1U;
    r.age = 1234U;
    r.n = 7U;

    memset(buf, 0x5A, sizeof(buf));
    len = hall_report_format(buf, sizeof(buf), &r);
    CHECK(len == strlen(expect));
    CHECK(strcmp(buf, expect) == 0);
    CHECK(len < sizeof(buf));
}

static void test_extremes(void)
{
    hall_report_t r;
    char buf[HALL_REPORT_LINE_MAX];
    size_t len;

    /* age / n 取 UINT32_MAX（10 位），是单行最坏长度。 */
    r.raw = 1U;
    r.near = 1U;
    r.state = 2U;
    r.ev = 2U;
    r.age = 4294967295UL;
    r.n = 4294967295UL;

    memset(buf, 0, sizeof(buf));
    len = hall_report_format(buf, sizeof(buf), &r);
    CHECK(strcmp(buf,
                 "H raw=1 near=1 state=2 age=4294967295 ev=2 n=4294967295\r\n") == 0);
    CHECK(len == strlen(buf));
    CHECK(len <= HALL_REPORT_LINE_MAX - 1U);
}

static void test_truncation_and_null(void)
{
    hall_report_t r;
    char small[8];
    char guard[16];
    size_t len;
    size_t i;

    r.raw = 0U;
    r.near = 0U;
    r.state = 1U;
    r.ev = 0U;
    r.age = 42U;
    r.n = 12345U;

    memset(guard, 0x5A, sizeof(guard));
    len = hall_report_format(guard, 5U, &r);
    CHECK(len > 5U);
    CHECK(guard[4] == '\0');
    for (i = 5U; i < sizeof(guard); i++)
    {
        CHECK(guard[i] == (char)0x5A);
    }

    memset(small, 0x5A, sizeof(small));
    len = hall_report_format(small, sizeof(small), &r);
    CHECK(len == strlen("H raw=0 near=0 state=1 age=42 ev=0 n=12345\r\n"));
    CHECK(small[sizeof(small) - 1U] == '\0');

    CHECK(hall_report_format(small, sizeof(small), NULL) == 0U);
    CHECK(small[0] == '\0');
    CHECK(hall_report_format(NULL, 0U, &r) == len);
    CHECK(hall_report_format(NULL, 16U, &r) == len);
}

static void test_cap_zero_and_one(void)
{
    hall_report_t r;
    char one = 0x5A;
    char two[2] = { 0x5A, 0x5A };

    r.raw = 0U;
    r.near = 0U;
    r.state = 0U;
    r.ev = 0U;
    r.age = 0U;
    r.n = 1U;

    CHECK(hall_report_format(&one, 0U, &r) > 0U);
    CHECK(one == 0x5A);
    CHECK(hall_report_format(two, 1U, &r) > 0U);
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
        printf("hall_report %d/%d PASS\n", g_checks, g_checks);
        return 0;
    }
    printf("hall_report %d/%d FAIL\n", g_checks - g_failures, g_checks);
    return 1;
}