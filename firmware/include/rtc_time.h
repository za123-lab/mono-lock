#ifndef RTC_TIME_H
#define RTC_TIME_H

#include <stdint.h>

/*
 * 纯 C 的 UTC 日历换算模块（无 HAL、无 RTOS、无 time.h、无动态分配）。
 * 用途：RTC 的 BCD 日历 <-> Unix 秒（docs/11 §2：UTC 秒用于证书与有效期），
 * 主机侧可直接单元测试（firmware/test/host/test_rtc_time.c）。
 *
 * 支持范围（含边界）：2000-01-01T00:00:00Z .. 2099-12-31T23:59:59Z，
 * 对应 Unix 秒 946684800 .. 4102444799（32 位无符号可容纳，不使用 32 位有符号数）。
 * 不处理时区/闰秒；不做 2000 年以前或 2100 年及以后的换算（P1-2 约定）。
 */

/* 返回 1=合法，0=非法；year 必须在 2000..2099。 */
int rtc_time_is_valid(uint32_t year, uint32_t month, uint32_t day,
                      uint32_t hour, uint32_t minute, uint32_t second);

/*
 * 日历分量（UTC，24 小时制）-> Unix 秒。
 * 成功返回 0 并写入 *out；失败返回负值且不修改 *out：
 *   RTC_TIME_ERR_ARG   —— out 为空指针；
 *   RTC_TIME_ERR_RANGE —— 日期/时间非法或年份超出 2000..2099。
 */
int rtc_time_to_unix(uint32_t year, uint32_t month, uint32_t day,
                     uint32_t hour, uint32_t minute, uint32_t second,
                     uint32_t *out);

/*
 * Unix 秒 -> 日历分量（UTC，24 小时制）。
 * 成功返回 0 并写入所有输出；失败返回负值且不修改任何输出：
 *   RTC_TIME_ERR_ARG   —— 任一输出指针为空；
 *   RTC_TIME_ERR_RANGE —— unix_seconds 不在 946684800..4102444799 内。
 */
int rtc_time_from_unix(uint32_t unix_seconds,
                       uint32_t *year, uint32_t *month, uint32_t *day,
                       uint32_t *hour, uint32_t *minute, uint32_t *second);

#define RTC_TIME_OK             0
#define RTC_TIME_ERR_ARG       (-1)
#define RTC_TIME_ERR_RANGE     (-2)

#endif /* RTC_TIME_H */
