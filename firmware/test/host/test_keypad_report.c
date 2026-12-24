/*
 * test_keypad_report.c — M2 键盘验证报告行格式化主机单元测试（gcc，无 HAL/RTOS）。
 * 覆盖：正常字段/十六进制补零与大写/最坏长度上界/截断不越界/NULL 约定。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "keypad_report.h"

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
    keypad_report_t r;
    char buf[KEYPAD_REPORT_LINE_MAX];
    const char *expect =
        "K raw=0001 held=01 ev=01 key=01 mode=0 len=1 n=7\r\n";
    size_t len;

    r.raw = 0x0001U;
    r.held = 0x01U;
    r.ev = 0x01U;
    r.key = 0x01U;
    r.mode = 0U;
    r.len = 1U;
    r.n = 7U;

    memset(buf, 0x5A, sizeof(buf));
    len = keypad_report_format(buf, sizeof(buf), &r);
    CHECK(len == strlen(expect));
    CHECK(strcmp(buf, expect) == 0);
    CHECK(len < sizeof(buf));
}

static void test_hex_and_extremes(void)
{
    keypad_report_t r;
    char buf[KEYPAD_REPORT_LINE_MAX];
    size_t len;

    /* 0xFFFE = 多键/鬼键锁出；事件码 9=REJECT_MULTI；mode/len 最大 255；n 最大 UINT32_MAX。 */
    r.raw = 0xFFFFU;
    r.held = 0xFFU;
    r.ev = 9U;
    r.key = 0xFEU;
    r.mode = 255U;
    r.len = 255U;
    r.n = 4294967295UL;

    memset(buf, 0, sizeof(buf));
    len = keypad_report_format(buf, sizeof(buf), &r);
    CHECK(strcmp(buf,
                 "K raw=FFFF held=FF ev=09 key=FE mode=255 len=255 n=4294967295\r\n") == 0);
    CHECK(len == strlen(buf));
    CHECK(len <= KEYPAD_REPORT_LINE_MAX - 1U);
}

static void test_truncation_and_null(void)
{
    keypad_report_t r;
    char small[8];
    char guard[16];
    size_t len;
    size_t i;

    r.raw = 0x0024U;
    r.held = 0x06U;
    r.ev = 3U;
    r.key = 0x06U;
    r.mode = 1U;
    r.len = 4U;
    r.n = 12345U;

    memset(guard, 0x5A, sizeof(guard));
    len = keypad_report_format(guard, 5U, &r);
    CHECK(len > 5U);
    CHECK(guard[4] == '\0');
    for (i = 5U; i < sizeof(guard); i++)
    {
        CHECK(guard[i] == (char)0x5A);
    }

    memset(small, 0x5A, sizeof(small));
    len = keypad_report_format(small, sizeof(small), &r);
    CHECK(len == strlen("K raw=0024 held=06 ev=03 key=06 mode=1 len=4 n=12345\r\n"));
    CHECK(small[sizeof(small) - 1U] == '\0');

    CHECK(keypad_report_format(small, sizeof(small), NULL) == 0U);
    CHECK(small[0] == '\0');
    CHECK(keypad_report_format(NULL, 0U, &r) == len);
    CHECK(keypad_report_format(NULL, 16U, &r) == len);
}

static void test_cap_zero_and_one(void)
{
    keypad_report_t r;
    char one = 0x5A;
    char two[2] = { 0x5A, 0x5A };

    r.raw = 0U;
    r.held = 0xFEU;
    r.ev = 0U;
    r.key = 0xFEU;
    r.mode = 0U;
    r.len = 0U;
    r.n = 1U;

    CHECK(keypad_report_format(&one, 0U, &r) > 0U);
    CHECK(one == 0x5A);
    CHECK(keypad_report_format(two, 1U, &r) > 0U);
    CHECK(two[0] == '\0');
    CHECK(two[1] == 0x5A);
}

int main(void)
{
    test_normal();
    test_hex_and_extremes();
    test_truncation_and_null();
    test_cap_zero_and_one();

    if (g_failures == 0)
    {
        printf("keypad_report %d/%d PASS\n", g_checks, g_checks);
        return 0;
    }
    printf("keypad_report %d/%d FAIL\n", g_checks - g_failures, g_checks);
    return 1;
}
