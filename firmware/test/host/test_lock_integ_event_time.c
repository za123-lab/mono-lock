/*
 * test_lock_integ_event_time.c —— 认证事件发生时间接入可信时钟的主机回归。
 *
 * 用 SIM 内存替身驱动真实 lock_integ 编排（同 test_lock_integ_temp_admin）：
 *   1) 未校时/时钟撤销：新事件 occurred_ms=0、time_trusted=0（时间未知待核）；
 *   2) 校时后新事件（含 PIN 与刷卡 UID 路径）：occurred_ms = 可信 UTC 秒*1000，
 *      time_trusted=1；
 *   3) 后续校时/撤销不回改已记录事件，不补造历史考勤时间。
 *
 * 仅证明主机 C 逻辑；TLS/HELLO/TIME 实板链路与 RTC 后备域仍待实板验证。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "sim_core.h"

#include "../../src/app/lock_integ.c"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void type_pin_hash(const char *digits)
{
    sim_type_digits(digits);
    sim_press_hash();
}

static uint64_t event_occurred_ms(uint32_t idx)
{
    lock_event_t e;

    memset(&e, 0, sizeof(e));
    if (lock_integ_event_peek_at(idx, &e) != 0)
    {
        return 0xFFFFFFFFFFFFFFFFULL;
    }
    return e.occurred_ms;
}

static uint8_t event_time_trusted(uint32_t idx)
{
    lock_event_t e;

    memset(&e, 0, sizeof(e));
    if (lock_integ_event_peek_at(idx, &e) != 0)
    {
        return 0xFFu;
    }
    return e.time_trusted;
}

int main(void)
{
    static const uint8_t CARD_A[4] = { 0x93u, 0x6Au, 0x65u, 0x16u };
    const uint64_t t1 = 1798296000000ULL;
    const uint64_t t2 = 1798296123000ULL;
    lock_event_t e;
    uint32_t n;

    sim_store_set_enabled(1);

    /* 1) 冷启动未校时：PIN 成功事件时间为未知，不写单调毫秒。
     * 先关门并等去抖稳定：整机门久开 5 s 阈值会在 5.1 s 等待期写入 ALERT 事件，干扰本组事件索引。 */
    sim_reset();
    sim_door_raw(1u);
    sim_advance_ms(100u);
    sim_flush_events();
    type_pin_hash("123456");
    sim_flush_events();
    n = lock_integ_event_count();
    CHECK(n == 1u);
    CHECK(lock_integ_event_peek_at(0u, &e) == 0);
    CHECK(e.method == LOCK_EVENT_METHOD_PIN && e.result == LOCK_EVENT_RESULT_OK);
    CHECK(e.time_trusted == 0u && e.occurred_ms == 0u);

    /* 2) 校时后（可信 UTC 秒 1798296000）：新事件可信毫秒；旧事件保持未知。 */
    lock_integ_set_clock(1798296000u, 1u);
    sim_advance_ms(5100u);
    type_pin_hash("123456");
    sim_flush_events();
    n = lock_integ_event_count();
    CHECK(n == 2u);
    CHECK(event_time_trusted(0u) == 0u && event_occurred_ms(0u) == 0u);
    CHECK(lock_integ_event_peek_at(1u, &e) == 0);
    CHECK(e.result == LOCK_EVENT_RESULT_OK && e.time_trusted == 1u && e.occurred_ms == t1);

    /* 3) 可信时钟撤销后新事件回到未知；已可信事件不被改写。 */
    lock_integ_set_clock(0u, 0u);
    sim_advance_ms(5100u);
    type_pin_hash("123456");
    sim_flush_events();
    n = lock_integ_event_count();
    CHECK(n == 3u);
    CHECK(event_time_trusted(1u) == 1u && event_occurred_ms(1u) == t1);
    CHECK(event_time_trusted(2u) == 0u && event_occurred_ms(2u) == 0u);

    /* 4) 刷卡成功路径（record_uid）同样使用可信 UTC 毫秒；非可信标志位不冒充可信。 */
    sim_reboot();
    sim_flush_events();
    lock_integ_set_clock(1798296123u, 0u);
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(120u);
    sim_card_remove();
    sim_advance_ms(300u);
    sim_flush_events();
    n = lock_integ_event_count();
    CHECK(n >= 1u);
    if (n >= 1u)
    {
        memset(&e, 0, sizeof(e));
        CHECK(lock_integ_event_peek_at(n - 1u, &e) == 0);
        CHECK(e.method == LOCK_EVENT_METHOD_CARD && e.result == LOCK_EVENT_RESULT_OK);
        CHECK(e.time_trusted == 0u && e.occurred_ms == 0u);
    }

    sim_reboot();
    sim_flush_events();
    lock_integ_set_clock(1798296123u, 1u);
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(120u);
    sim_card_remove();
    sim_advance_ms(300u);
    sim_flush_events();
    n = lock_integ_event_count();
    CHECK(n >= 1u);
    if (n >= 1u)
    {
        memset(&e, 0, sizeof(e));
        CHECK(lock_integ_event_peek_at(n - 1u, &e) == 0);
        CHECK(e.method == LOCK_EVENT_METHOD_CARD && e.result == LOCK_EVENT_RESULT_OK);
        CHECK(e.uid_len == 4u && memcmp(e.uid, CARD_A, 4u) == 0);
        CHECK(e.time_trusted == 1u && e.occurred_ms == t2);
    }

    printf("test_lock_integ_event_time: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_fails, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
