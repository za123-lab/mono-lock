/*
 * test_rtc_time.c — rtc_time 纯 C UTC 日历换算主机单元测试（gcc，无 HAL/RTOS）。
 * 覆盖：已知 Unix 时间向量、闰年/月末边界、2000..2099 全部日期逐日往返、
 *       失败路径不写输出、空指针与越界参数。
 */
#include <stdio.h>
#include <stdint.h>
#include "rtc_time.h"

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

/* 2000-01-01T00:00:00Z（基点）。 */
#define BASE_UNIX 946684800U
/* 2099-12-31T23:59:59Z（支持上界）。 */
#define MAX_UNIX 4102444799U

static void test_known_vectors(void)
{
    uint32_t t = 0U;
    uint32_t y, mo, d, h, mi, s;

    CHECK(rtc_time_to_unix(2000U, 1U, 1U, 0U, 0U, 0U, &t) == RTC_TIME_OK);
    CHECK(t == BASE_UNIX);

    CHECK(rtc_time_to_unix(2024U, 2U, 29U, 0U, 0U, 0U, &t) == RTC_TIME_OK);
    CHECK(t == 1709164800U);

    CHECK(rtc_time_to_unix(2026U, 12U, 24U, 10U, 17U, 53U, &t) == RTC_TIME_OK);
    CHECK(t == 1798107473U);

    CHECK(rtc_time_to_unix(2099U, 12U, 31U, 23U, 59U, 59U, &t) == RTC_TIME_OK);
    CHECK(t == MAX_UNIX);

    CHECK(rtc_time_from_unix(BASE_UNIX, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_OK);
    CHECK((y == 2000U) && (mo == 1U) && (d == 1U) && (h == 0U) && (mi == 0U) && (s == 0U));

    CHECK(rtc_time_from_unix(1709164800U, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_OK);
    CHECK((y == 2024U) && (mo == 2U) && (d == 29U) && (h == 0U) && (mi == 0U) && (s == 0U));

    CHECK(rtc_time_from_unix(MAX_UNIX, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_OK);
    CHECK((y == 2099U) && (mo == 12U) && (d == 31U) && (h == 23U) && (mi == 59U) && (s == 59U));
}

static void test_leap_years(void)
{
    uint32_t t = 0U;

    /* 2000 是闰年（400 整除），2100 不是闰年（但超出支持范围）。 */
    CHECK(rtc_time_is_valid(2000U, 2U, 29U, 0U, 0U, 0U) == 1);
    CHECK(rtc_time_is_valid(2001U, 2U, 29U, 0U, 0U, 0U) == 0);
    CHECK(rtc_time_is_valid(2004U, 2U, 29U, 0U, 0U, 0U) == 1);
    CHECK(rtc_time_is_valid(2024U, 2U, 29U, 0U, 0U, 0U) == 1);
    CHECK(rtc_time_is_valid(2099U, 2U, 29U, 0U, 0U, 0U) == 0);
    CHECK(rtc_time_to_unix(2001U, 2U, 29U, 0U, 0U, 0U, &t) == RTC_TIME_ERR_RANGE);

    /* 平年/闰年 3 月 1 日相差整一天。 */
    {
        uint32_t t_mar1_leap = 0U;
        uint32_t t_feb28 = 0U;

        CHECK(rtc_time_to_unix(2023U, 3U, 1U, 0U, 0U, 0U, &t) == RTC_TIME_OK);
        CHECK(rtc_time_to_unix(2024U, 3U, 1U, 0U, 0U, 0U, &t_mar1_leap) == RTC_TIME_OK);
        CHECK(rtc_time_to_unix(2024U, 2U, 28U, 0U, 0U, 0U, &t_feb28) == RTC_TIME_OK);
        /* 2024-02-28T00:00:00Z -> 2024-03-01T00:00:00Z 跨 2 天（含 29 日）。 */
        CHECK((t_mar1_leap - t_feb28) == (2U * 86400U));
        CHECK(t_mar1_leap == 1709251200U);
    }
}

static void test_invalid_arguments(void)
{
    uint32_t t = 0xDEADBEEFU;
    uint32_t y = 0x11111111U, mo = 0x22222222U, d = 0x33333333U;
    uint32_t h = 0x44444444U, mi = 0x55555555U, s = 0x66666666U;

    CHECK(rtc_time_to_unix(2000U, 1U, 1U, 0U, 0U, 0U, NULL) == RTC_TIME_ERR_ARG);
    CHECK(rtc_time_from_unix(BASE_UNIX, NULL, &mo, &d, &h, &mi, &s) == RTC_TIME_ERR_ARG);
    CHECK(rtc_time_from_unix(BASE_UNIX, &y, NULL, &d, &h, &mi, &s) == RTC_TIME_ERR_ARG);
    CHECK(rtc_time_from_unix(BASE_UNIX, &y, &mo, NULL, &h, &mi, &s) == RTC_TIME_ERR_ARG);
    CHECK(rtc_time_from_unix(BASE_UNIX, &y, &mo, &d, NULL, &mi, &s) == RTC_TIME_ERR_ARG);
    CHECK(rtc_time_from_unix(BASE_UNIX, &y, &mo, &d, &h, NULL, &s) == RTC_TIME_ERR_ARG);
    CHECK(rtc_time_from_unix(BASE_UNIX, &y, &mo, &d, &h, &mi, NULL) == RTC_TIME_ERR_ARG);
    /* 失败不修改任何输出（上面各次失败后仍为原哨兵值）。 */
    CHECK((y == 0x11111111U) && (mo == 0x22222222U) && (d == 0x33333333U));
    CHECK((h == 0x44444444U) && (mi == 0x55555555U) && (s == 0x66666666U));

    /* 日历字段越界：失败不写 *out。 */
    CHECK(rtc_time_to_unix(1999U, 12U, 31U, 23U, 59U, 59U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2100U, 1U, 1U, 0U, 0U, 0U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2026U, 0U, 1U, 0U, 0U, 0U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2026U, 13U, 1U, 0U, 0U, 0U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2026U, 1U, 0U, 0U, 0U, 0U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2026U, 1U, 32U, 0U, 0U, 0U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2026U, 4U, 31U, 0U, 0U, 0U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2026U, 1U, 1U, 24U, 0U, 0U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2026U, 1U, 1U, 0U, 60U, 0U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);
    CHECK(rtc_time_to_unix(2026U, 1U, 1U, 0U, 0U, 60U, &t) == RTC_TIME_ERR_RANGE);
    CHECK(t == 0xDEADBEEFU);

    /* Unix 秒越界：失败不写任何输出。 */
    CHECK(rtc_time_from_unix(BASE_UNIX - 1U, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_ERR_RANGE);
    CHECK(rtc_time_from_unix(MAX_UNIX + 1U, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_ERR_RANGE);
    CHECK(rtc_time_from_unix(0U, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_ERR_RANGE);
    CHECK((y == 0x11111111U) && (mo == 0x22222222U) && (d == 0x33333333U));
    CHECK((h == 0x44444444U) && (mi == 0x55555555U) && (s == 0x66666666U));
}

static void test_every_day_roundtrip(void)
{
    uint32_t unix_sec = BASE_UNIX;
    uint32_t day_idx;
    uint32_t prev_y = 2000U, prev_mo = 1U, prev_d = 1U;

    /*
     * 2000-01-01 .. 2099-12-31 共 36525 天；每天 00:00:00 做 from_unix -> to_unix 往返，
     * 并核对日期逐日递增（不跳日、不重复）。末尾时刻单独核秒内进位。
     */
    for (day_idx = 0U; day_idx < 36525U; day_idx++)
    {
        uint32_t y, mo, d, h, mi, s;
        uint32_t back = 0U;

        CHECK(rtc_time_from_unix(unix_sec, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_OK);
        CHECK((h == 0U) && (mi == 0U) && (s == 0U));
        CHECK(rtc_time_is_valid(y, mo, d, h, mi, s) == 1);
        CHECK(rtc_time_to_unix(y, mo, d, h, mi, s, &back) == RTC_TIME_OK);
        CHECK(back == unix_sec);

        if (day_idx > 0U)
        {
            /* 与前一日相比：月/日必须前进一格（跨月/跨年由合法性断言兜底）。 */
            CHECK((y != prev_y) || (mo != prev_mo) || (d != prev_d));
            CHECK((y > prev_y) || ((y == prev_y) && (mo > prev_mo)) ||
                  ((y == prev_y) && (mo == prev_mo) && (d > prev_d)));
        }
        prev_y = y;
        prev_mo = mo;
        prev_d = d;
        unix_sec += 86400U;
    }

    /* 上界当日最后一秒往返。 */
    {
        uint32_t y, mo, d, h, mi, s;
        uint32_t back = 0U;
        CHECK(rtc_time_from_unix(MAX_UNIX, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_OK);
        CHECK((y == 2099U) && (mo == 12U) && (d == 31U));
        CHECK((h == 23U) && (mi == 59U) && (s == 59U));
        CHECK(rtc_time_to_unix(y, mo, d, h, mi, s, &back) == RTC_TIME_OK);
        CHECK(back == MAX_UNIX);
    }
}

int main(void)
{
    test_known_vectors();
    test_leap_years();
    test_invalid_arguments();
    test_every_day_roundtrip();

    printf("test_rtc_time: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
