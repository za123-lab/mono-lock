/*
 * test_rfid_report.c — RFID 报告行格式化主机单元测试（gcc）。
 * 覆盖：有卡 4/10 字节 UID 大写十六进制、无卡 uid=-、字段顺序、最坏长度与截断、NULL/小缓冲。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "rfid_report.h"

static int g_checks;
static int g_failures;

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

static void test_present_4(void)
{
    rfid_report_t r;
    char buf[RFID_REPORT_LINE_MAX];

    memset(&r, 0, sizeof(r));
    r.ver = 0x91u;
    r.present = 1u;
    r.uid[0] = 0xDEu; r.uid[1] = 0xADu; r.uid[2] = 0xBEu; r.uid[3] = 0xEFu;
    r.uid_len = 4u;
    r.ev = 1u;
    r.age = 20u;
    r.n = 7u;

    (void)rfid_report_format(buf, sizeof(buf), &r);
    CHECK(strcmp(buf, "R ver=145 present=1 uid=DEADBEEF len=4 ev=1 age=20 n=7\r\n") == 0);
}

static void test_absent(void)
{
    rfid_report_t r;
    char buf[RFID_REPORT_LINE_MAX];

    memset(&r, 0, sizeof(r));
    r.ver = 0x92u;
    r.present = 0u;
    r.uid_len = 0u;
    r.ev = 2u;
    r.age = 0u;
    r.n = 9u;
    (void)rfid_report_format(buf, sizeof(buf), &r);
    CHECK(strcmp(buf, "R ver=146 present=0 uid=- len=0 ev=2 age=0 n=9\r\n") == 0);
}

static void test_present_10(void)
{
    rfid_report_t r;
    char buf[RFID_REPORT_LINE_MAX];
    uint8_t i;

    memset(&r, 0, sizeof(r));
    r.ver = 0x91u;
    r.present = 1u;
    for (i = 0u; i < 10u; i++)
    {
        r.uid[i] = (uint8_t)(i + 1u); /* 0102030405060708090A */
    }
    r.uid_len = 10u;
    r.ev = 1u;
    r.age = 100u;
    r.n = 1u;
    (void)rfid_report_format(buf, sizeof(buf), &r);
    CHECK(strstr(buf, "uid=0102030405060708090A len=10") != NULL);
}

static void test_truncation_and_null(void)
{
    rfid_report_t r;
    char small[8];
    size_t need;

    memset(&r, 0, sizeof(r));
    r.ver = 0x91u;
    r.present = 1u;
    r.uid[0] = 0xABu;
    r.uid_len = 1u;
    r.n = 1u;

    need = rfid_report_format(NULL, 0, &r); /* 只取长度 */
    CHECK(need > 0u);
    CHECK(need < (size_t)RFID_REPORT_LINE_MAX);

    memset(small, 'X', sizeof(small));
    CHECK(rfid_report_format(small, sizeof(small), &r) == need);
    CHECK(small[sizeof(small) - 1u] == '\0'); /* 始终 NUL 结尾 */

    CHECK(rfid_report_format(NULL, 0, NULL) == 0u);
    CHECK(rfid_report_format(small, sizeof(small), NULL) == 0u);
    CHECK(small[0] == '\0');
}

int main(void)
{
    test_present_4();
    test_absent();
    test_present_10();
    test_truncation_and_null();

    printf("test_rfid_report: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}