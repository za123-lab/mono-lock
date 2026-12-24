#include "rtc_time.h"

/*
 * UTC 日历换算实现约束：
 *  - 只用 uint32_t / uint64_t 无符号运算，避免 32 位有符号溢出；
 *  - 年份限定在 2000..2099，故可用 2000-01-01T00:00:00Z（946684800）作基点；
 *  - 查表与循环均为常数上界（≤100 年、≤12 月），无动态分配、无 time.h；
 *  - 换算只认 UTC，不处理本地时区与闰秒（见 docs/11 §2）。
 */

#define RTC_TIME_YEAR_MIN       2000U
#define RTC_TIME_YEAR_MAX       2099U
#define RTC_TIME_UNIX_BASE      946684800U   /* 2000-01-01T00:00:00Z */
#define RTC_TIME_UNIX_MAX       4102444799U  /* 2099-12-31T23:59:59Z */
#define RTC_TIME_SECONDS_DAY    86400U

/* 公历闰年规则：4 整除且非 100 整除，或 400 整除（2000 为闰年，2100 不是）。 */
static int rtc_time_is_leap(uint32_t year)
{
    if ((year % 4U) != 0U)
    {
        return 0;
    }
    if ((year % 100U) != 0U)
    {
        return 1;
    }
    return ((year % 400U) == 0U) ? 1 : 0;
}

static uint32_t rtc_time_days_in_year(uint32_t year)
{
    return rtc_time_is_leap(year) ? 366U : 365U;
}

/* 调用方保证 month 在 1..12；仅 2 月随闰年变化。 */
static uint32_t rtc_time_days_in_month(uint32_t year, uint32_t month)
{
    static const uint32_t days[12] =
    {
        31U, 28U, 31U, 30U, 31U, 30U,
        31U, 31U, 30U, 31U, 30U, 31U
    };

    if (month == 2U)
    {
        return rtc_time_is_leap(year) ? 29U : 28U;
    }
    return days[month - 1U];
}

int rtc_time_is_valid(uint32_t year, uint32_t month, uint32_t day,
                      uint32_t hour, uint32_t minute, uint32_t second)
{
    if ((year < RTC_TIME_YEAR_MIN) || (year > RTC_TIME_YEAR_MAX))
    {
        return 0;
    }
    if ((month < 1U) || (month > 12U))
    {
        return 0;
    }
    if ((day < 1U) || (day > rtc_time_days_in_month(year, month)))
    {
        return 0;
    }
    if ((hour > 23U) || (minute > 59U) || (second > 59U))
    {
        return 0;
    }
    return 1;
}

int rtc_time_to_unix(uint32_t year, uint32_t month, uint32_t day,
                     uint32_t hour, uint32_t minute, uint32_t second,
                     uint32_t *out)
{
    uint32_t days = 0U;
    uint32_t y;
    uint32_t m;
    uint64_t total;

    if (out == 0)
    {
        return RTC_TIME_ERR_ARG;
    }
    if (rtc_time_is_valid(year, month, day, hour, minute, second) == 0)
    {
        return RTC_TIME_ERR_RANGE;
    }

    /* 2000-01-01 起经过的整日数。 */
    for (y = RTC_TIME_YEAR_MIN; y < year; y++)
    {
        days += rtc_time_days_in_year(y);
    }
    for (m = 1U; m < month; m++)
    {
        days += rtc_time_days_in_month(year, m);
    }
    days += day - 1U;

    /* 上界 36524 天 * 86400 + 86399 = 3155759999，加基点后 4102444799，不溢出 uint32。 */
    total = ((uint64_t) days * (uint64_t) RTC_TIME_SECONDS_DAY)
            + ((uint64_t) hour * 3600ULL)
            + ((uint64_t) minute * 60ULL)
            + (uint64_t) second
            + (uint64_t) RTC_TIME_UNIX_BASE;

    /* 成功路径最后写 *out，失败路径保证不写。 */
    *out = (uint32_t) total;
    return RTC_TIME_OK;
}

int rtc_time_from_unix(uint32_t unix_seconds,
                       uint32_t *year, uint32_t *month, uint32_t *day,
                       uint32_t *hour, uint32_t *minute, uint32_t *second)
{
    uint32_t local_year = RTC_TIME_YEAR_MIN;
    uint32_t local_month = 1U;
    uint32_t local_day;
    uint32_t local_hour;
    uint32_t local_minute;
    uint32_t local_second;
    uint32_t days;
    uint32_t sec_of_day;
    uint32_t u;

    if ((year == 0) || (month == 0) || (day == 0)
        || (hour == 0) || (minute == 0) || (second == 0))
    {
        return RTC_TIME_ERR_ARG;
    }
    if ((unix_seconds < RTC_TIME_UNIX_BASE) || (unix_seconds > RTC_TIME_UNIX_MAX))
    {
        return RTC_TIME_ERR_RANGE;
    }

    u = unix_seconds - RTC_TIME_UNIX_BASE;
    days = u / RTC_TIME_SECONDS_DAY;
    sec_of_day = u % RTC_TIME_SECONDS_DAY;

    while (days >= rtc_time_days_in_year(local_year))
    {
        days -= rtc_time_days_in_year(local_year);
        local_year++;
    }
    while (days >= rtc_time_days_in_month(local_year, local_month))
    {
        days -= rtc_time_days_in_month(local_year, local_month);
        local_month++;
    }
    local_day = days + 1U;
    local_hour = sec_of_day / 3600U;
    local_minute = (sec_of_day % 3600U) / 60U;
    local_second = sec_of_day % 60U;

    /* 防御性自检：内部换算结果必须合法，否则不写任何输出。 */
    if (rtc_time_is_valid(local_year, local_month, local_day,
                          local_hour, local_minute, local_second) == 0)
    {
        return RTC_TIME_ERR_RANGE;
    }

    *year = local_year;
    *month = local_month;
    *day = local_day;
    *hour = local_hour;
    *minute = local_minute;
    *second = local_second;
    return RTC_TIME_OK;
}
