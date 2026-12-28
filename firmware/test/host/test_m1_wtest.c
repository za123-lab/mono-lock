/*
 * test_m1_wtest.c — M1 写测报告行 "W ..." 格式化主机单元测试（gcc，无 HAL/RTOS）。
 * 覆盖：正常字段、负值/SKIP/MISMATCH、INT32_MIN/UINT32_MAX 最坏长度上界、
 *       截断不越界、NULL 指针与空缓冲约定。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "m1_selftest.h"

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
    m1_wtest_t w;
    char buf[M1_WTEST_LINE_MAX];
    const char *expect = "W eepw=0 eepr=0 eeps=52480 fst=1 fsum=61440\r\n";
    size_t len;

    w.eepw = 0;
    w.eepr = 0;
    w.eeps = 52480U;   /* 256*205 示例原值字节和 */
    w.fst = M1_FST_WRITTEN;
    w.fsum = 61440U;   /* 4096*255 mod 65536 = 全空扇区字节和 */

    memset(buf, 0x5A, sizeof(buf));
    len = m1_wtest_format(buf, sizeof(buf), &w);
    CHECK(len == strlen(expect));
    CHECK(strcmp(buf, expect) == 0);
    CHECK(len < sizeof(buf));
}

static void test_negative_and_skip(void)
{
    m1_wtest_t w;
    char buf[M1_WTEST_LINE_MAX];
    size_t len;

    w.eepw = M1_WTEST_SKIP;      /* -1001 */
    w.eepr = M1_WTEST_MISMATCH;  /* -1002 */
    w.eeps = 0U;
    w.fst = -8;                  /* 驱动错误码示例 */
    w.fsum = 0U;

    len = m1_wtest_format(buf, sizeof(buf), &w);
    CHECK(strcmp(buf, "W eepw=-1001 eepr=-1002 eeps=0 fst=-8 fsum=0\r\n") == 0);
    CHECK(len == strlen(buf));
}

static void test_worst_case_and_truncation(void)
{
    m1_wtest_t w;
    char buf[M1_WTEST_LINE_MAX];
    char small[16];
    size_t len;
    size_t i;

    w.eepw = INT32_MIN;
    w.eepr = INT32_MIN;
    w.eeps = UINT32_MAX;
    w.fst = INT32_MIN;
    w.fsum = UINT32_MAX;

    len = m1_wtest_format(buf, sizeof(buf), &w);
    CHECK(len < M1_WTEST_LINE_MAX);
    CHECK(len == strlen(buf));
    CHECK(strstr(buf, "eepw=-2147483648") != NULL);
    CHECK(strstr(buf, "eeps=4294967295") != NULL);
    CHECK(strstr(buf, "fsum=4294967295") != NULL);

    /* 截断：返回所需长度，写入 cap-1 字节并以 NUL 结尾，不越界。 */
    memset(small, 0x5A, sizeof(small));
    len = m1_wtest_format(small, sizeof(small), &w);
    CHECK(len > sizeof(small));
    CHECK(small[sizeof(small) - 1U] == '\0');
    for (i = 0U; i < (sizeof(small) - 1U); i++)
    {
        CHECK(small[i] != 0x5A);
    }
}

static void test_null_and_zero_cap(void)
{
    m1_wtest_t w;
    char buf[32];
    size_t len;

    w.eepw = 0;
    w.eepr = 0;
    w.eeps = 1U;
    w.fst = M1_FST_PERSIST_ERASED;
    w.fsum = 2U;

    buf[0] = 'X';
    CHECK(m1_wtest_format(buf, sizeof(buf), NULL) == 0U);
    CHECK(buf[0] == '\0');

    len = m1_wtest_format(NULL, 0U, &w);
    CHECK(len > 0U);
    CHECK(m1_wtest_format(NULL, sizeof(buf), &w) == len);

    memset(buf, 0x5A, sizeof(buf));
    CHECK(m1_wtest_format(buf, 0U, &w) == len);
    CHECK(buf[0] == 0x5A);
}

static void test_eepa(void)
{
    m1_eepa_t e;
    char buf[M1_EEPA_LINE_MAX];
    size_t len;

    e.state = M1_EEPA_PERSIST_OK;
    e.sum = 12345U;
    len = m1_eepa_format(buf, sizeof(buf), &e);
    CHECK(strcmp(buf, "A eepA=2 eepAs=12345\r\n") == 0);
    CHECK(len == strlen(buf));

    e.state = M1_WTEST_MISMATCH;   /* -1002 驱动错误码示例 */
    e.sum = UINT32_MAX;
    len = m1_eepa_format(buf, sizeof(buf), &e);
    CHECK(strcmp(buf, "A eepA=-1002 eepAs=4294967295\r\n") == 0);
    CHECK(len < M1_EEPA_LINE_MAX);

    buf[0] = 'X';
    CHECK(m1_eepa_format(buf, sizeof(buf), NULL) == 0U);
    CHECK(buf[0] == '\0');
}

int main(void)
{
    test_normal();
    test_negative_and_skip();
    test_worst_case_and_truncation();
    test_null_and_zero_cap();
    test_eepa();

    printf("test_m1_wtest: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
