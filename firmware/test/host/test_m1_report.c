/*
 * test_m1_report.c — M1 自检报告行格式化主机单元测试（gcc，无 HAL/RTOS）。
 * 覆盖：正常字段/负值/INT32_MIN/十六进制补零、最坏长度上界、截断不越界、
 *       NULL 指针与空缓冲约定。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "m1_report.h"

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
    m1_report_t r;
    char buf[M1_REPORT_LINE_MAX];
    const char *expect =
        "M1 eep=0 jedec=EF4018 jrc=0 lse=0 first=1 rtc=0 sec=1767225600 tick=1234 n=7\r\n";
    size_t len;

    r.eep = 0;
    r.jedec = 0xEF4018UL;
    r.jrc = 0;
    r.lse = 0;
    r.first = 1U;
    r.rtc = 0;
    r.sec = 1767225600UL;
    r.tick = 1234U;
    r.n = 7U;

    memset(buf, 0x5A, sizeof(buf));
    len = m1_report_format(buf, sizeof(buf), &r);
    CHECK(len == strlen(expect));
    CHECK(strcmp(buf, expect) == 0);
    CHECK(len < sizeof(buf));
}

static void test_negative_and_hex(void)
{
    m1_report_t r;
    char buf[M1_REPORT_LINE_MAX];
    size_t len;

    r.eep = -2;              /* NACK */
    r.jedec = 0x00C840U;     /* 前导零必须补齐为 6 位 */
    r.jrc = -8;              /* JEDEC 不符 */
    r.lse = -3;              /* LSE 失败 */
    r.first = 0U;
    r.rtc = -2;              /* 未初始化 */
    r.sec = 0U;
    r.tick = 0U;
    r.n = 1U;

    len = m1_report_format(buf, sizeof(buf), &r);
    CHECK(strcmp(buf, "M1 eep=-2 jedec=00C840 jrc=-8 lse=-3 first=0 rtc=-2 sec=0 tick=0 n=1\r\n") == 0);
    CHECK(len == strlen(buf));

    /* INT32_MIN 必须正确输出，不得因取负溢出。 */
    r.eep = (int32_t)(-2147483647 - 1);
    len = m1_report_format(buf, sizeof(buf), &r);
    CHECK(strstr(buf, "eep=-2147483648 ") != NULL);
    CHECK(len == strlen(buf));
}

static void test_worst_case_and_truncation(void)
{
    m1_report_t r;
    char big[M1_REPORT_LINE_MAX + 16];
    char small[16];
    size_t len;
    size_t i;

    r.eep = (int32_t)(-2147483647 - 1);
    r.jedec = 0xFFFFFFUL;
    r.jrc = (int32_t)(-2147483647 - 1);
    r.lse = (int32_t)(-2147483647 - 1);
    r.first = 0xFFFFFFFFUL;
    r.rtc = (int32_t)(-2147483647 - 1);
    r.sec = 0xFFFFFFFFUL;
    r.tick = 0xFFFFFFFFUL;
    r.n = 0xFFFFFFFFUL;

    memset(big, 0x5A, sizeof(big));
    len = m1_report_format(big, sizeof(big), &r);
    CHECK(len == strlen(big));
    CHECK((len + 1U) <= M1_REPORT_LINE_MAX); /* 最坏长度加 NUL 不超过行缓冲上限 */
    CHECK(len > 100U);
    for (i = len + 1U; i < sizeof(big); i++)
    {
        CHECK(big[i] == 0x5A); /* 不越界写 */
    }
    CHECK(big[len] == '\0');
    CHECK((big[len - 2U] == '\r') && (big[len - 1U] == '\n'));

    /* 截断：返回完整所需长度，只写 cap-1 个字符并以 NUL 结尾，尾后字节不动。 */
    memset(small, 0x5A, sizeof(small));
    CHECK(m1_report_format(small, sizeof(small), &r) == len);
    CHECK(strlen(small) == (sizeof(small) - 1U));
    CHECK(small[sizeof(small) - 1U] == '\0');
    CHECK(small[0] == 'M');
    CHECK(small[1] == '1');

    /* cap==1：只写 NUL。 */
    small[0] = 'X';
    CHECK(m1_report_format(small, 1U, &r) == len);
    CHECK(small[0] == '\0');
}

static void test_null_and_zero_cap(void)
{
    m1_report_t r;
    char buf[32];
    size_t len;

    r.eep = 0;
    r.jedec = 0xEF4018UL;
    r.jrc = 0;
    r.lse = 0;
    r.first = 0U;
    r.rtc = 0;
    r.sec = 0U;
    r.tick = 0U;
    r.n = 1U;

    /* s==NULL：返回 0；buf 非空时写空串。 */
    buf[0] = 'X';
    CHECK(m1_report_format(buf, sizeof(buf), NULL) == 0U);
    CHECK(buf[0] == '\0');

    /* buf==NULL：只返回所需长度，不写任何东西。 */
    len = m1_report_format(NULL, 0U, &r);
    CHECK(len > 0U);
    CHECK(m1_report_format(NULL, sizeof(buf), &r) == len);

    /* cap==0 且 buf 非空：不写缓冲。 */
    memset(buf, 0x5A, sizeof(buf));
    CHECK(m1_report_format(buf, 0U, &r) == len);
    CHECK(buf[0] == 0x5A);
}

int main(void)
{
    test_normal();
    test_negative_and_hex();
    test_worst_case_and_truncation();
    test_null_and_zero_cap();

    printf("test_m1_report: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
