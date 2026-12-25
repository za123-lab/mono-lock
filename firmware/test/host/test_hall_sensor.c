/*
 * test_hall_sensor.c — 霍尔门磁 DOUT 状态机主机单测（纯 C，无 HAL/RTOS）。
 * 覆盖：init 后 UNKNOWN、完整去抖窗、毛刺/抖动、候选重启、同态不重复、
 *       丢样重启、uint32 回绕、电平极性/归一化、debounce 边界、NULL 防御、
 *       随机序列不变量（事件只在状态改变时产生，且不出现 UNKNOWN 事件）。
 */
#include <stdio.h>
#include <stdint.h>
#include "hall_sensor.h"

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

static void test_init_and_null(void)
{
    hall_sensor_t s;

    hall_sensor_init(&s, 0U, 30U, 1000U);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(s.debounce_ms == 30U);
    CHECK(s.near_level == 0U);
    CHECK(s.raw_level == 0U);
    CHECK(s.candidate_valid == 0U);
    CHECK(s.feed_valid == 0U);
    CHECK(s.candidate_since_ms == 1000U);
    CHECK(s.stable_since_ms == 1000U);
    CHECK(s.last_feed_ms == 1000U);
    CHECK(hall_sensor_state_age_ms(&s, 1000U) == 0U);
    CHECK(hall_sensor_state_age_ms(&s, 999999U) == 0U);

    hall_sensor_init(NULL, 0U, 30U, 0U);
    CHECK(hall_sensor_state(NULL) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_state_age_ms(NULL, 1U) == 0U);
    CHECK(hall_sensor_feed(NULL, 1U, 1U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(NULL, 0U, 1U) == HALL_EV_NONE);

    /* 非 0 的 near_level 归一化为 1。 */
    hall_sensor_init(&s, 0xFFU, 30U, 0U);
    CHECK(s.near_level == 1U);
}

static void test_first_state_requires_debounce(void)
{
    hall_sensor_t s;

    /* 低电平=靠近；上电先读到高电平（离开）。 */
    hall_sensor_init(&s, 0U, 30U, 1000U);
    CHECK(hall_sensor_feed(&s, 1U, 1000U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(s.raw_level == 1U);
    CHECK(hall_sensor_feed(&s, 1U, 1010U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 1020U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_feed(&s, 1U, 1029U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_feed(&s, 1U, 1030U) == HALL_EV_FAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_state(&s) != HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_state_age_ms(&s, 1030U) == 0U);
    CHECK(hall_sensor_state_age_ms(&s, 1059U) == 29U);
    CHECK(hall_sensor_state_age_ms(&s, 1060U) == 30U);
    CHECK(hall_sensor_feed(&s, 1U, 1030U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 1060U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);

    /* 上电先短促读到低电平（< 去抖窗）后回到高：不得先报 NEAR。 */
    hall_sensor_init(&s, 0U, 30U, 0U);
    CHECK(hall_sensor_feed(&s, 0U, 0U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 10U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 20U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 25U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_feed(&s, 1U, 50U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 54U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_feed(&s, 1U, 55U) == HALL_EV_FAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
}

static void test_edges_and_no_duplicate(void)
{
    hall_sensor_t s;
    uint32_t t;

    hall_sensor_init(&s, 0U, 30U, 0U);
    CHECK(hall_sensor_feed(&s, 1U, 0U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 10U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 20U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 30U) == HALL_EV_FAR);

    for (t = 40U; t <= 190U; t += 10U)
    {
        CHECK(hall_sensor_feed(&s, 1U, t) == HALL_EV_NONE);
    }
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);

    /* FAR→NEAR：200 起算，229 仍不确认，230 恰好满 30 ms。 */
    CHECK(hall_sensor_feed(&s, 0U, 200U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 210U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 220U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 229U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_feed(&s, 0U, 230U) == HALL_EV_NEAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
    CHECK(hall_sensor_state_age_ms(&s, 230U) == 0U);

    for (t = 240U; t <= 300U; t += 10U)
    {
        CHECK(hall_sensor_feed(&s, 0U, t) == HALL_EV_NONE);
    }
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
    CHECK(hall_sensor_state_age_ms(&s, 300U) == 70U);

    /* NEAR→FAR 同样要满窗。 */
    CHECK(hall_sensor_feed(&s, 1U, 300U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 310U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 320U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 329U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 330U) == HALL_EV_FAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_feed(&s, 1U, 330U) == HALL_EV_NONE);
    CHECK(hall_sensor_state_age_ms(&s, 330U) == 0U);
    CHECK(hall_sensor_state_age_ms(&s, 331U) == 1U);
}

static void test_glitch_and_chatter(void)
{
    hall_sensor_t s;
    int i;

    hall_sensor_init(&s, 0U, 30U, 0U);
    CHECK(hall_sensor_feed(&s, 1U, 0U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 10U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 20U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 30U) == HALL_EV_FAR);

    /* 20 ms 的 NEAR 毛刺后回到 FAR：不改变状态，也不产生 FAR 重复事件。 */
    CHECK(hall_sensor_feed(&s, 0U, 40U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 50U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 60U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 70U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_state_age_ms(&s, 70U) == 40U);

    /* 持续到 129 才回 FAR（100→129，29 ms）仍不确认。 */
    CHECK(hall_sensor_feed(&s, 0U, 100U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 110U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 120U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 129U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);

    /* 恰好 30 ms 才确认 NEAR。 */
    CHECK(hall_sensor_feed(&s, 0U, 200U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 210U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 220U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 229U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 230U) == HALL_EV_NEAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);

    /* 10 ms 持续翻转 100 ms：不产生事件，也不丢当前 NEAR。 */
    for (i = 0; i < 10; i++)
    {
        uint8_t raw = ((i % 2) == 0) ? 1U : 0U;
        CHECK(hall_sensor_feed(&s, raw, 300U + (uint32_t)i * 10U) == HALL_EV_NONE);
        CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
    }

    /* 抖动停止并保持回 NEAR：原本就是 NEAR，不得重复报事件。 */
    CHECK(hall_sensor_feed(&s, 0U, 400U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 410U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 420U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 430U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
    CHECK(hall_sensor_state_age_ms(&s, 430U) == 200U);
}

static void test_candidate_restart(void)
{
    hall_sensor_t s;

    hall_sensor_init(&s, 0U, 30U, 0U);
    CHECK(hall_sensor_feed(&s, 1U, 0U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 10U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 20U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 30U) == HALL_EV_FAR);

    /* FAR→NEAR 途中抖回 FAR；NEAR 必须从 130 重新计满 30 ms。 */
    CHECK(hall_sensor_feed(&s, 0U, 100U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 110U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 120U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_feed(&s, 0U, 130U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 140U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 150U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 159U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_feed(&s, 0U, 160U) == HALL_EV_NEAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
    CHECK(s.stable_since_ms == 160U);

    /* 已稳定 NEAR 时短时回 FAR 再回 NEAR：不重复 NEAR 事件，起始时间不变。 */
    CHECK(hall_sensor_feed(&s, 1U, 200U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 220U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
    CHECK(hall_sensor_feed(&s, 0U, 230U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 259U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 260U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
    CHECK(hall_sensor_state_age_ms(&s, 260U) == 100U);
    CHECK(s.stable_since_ms == 160U);
}

static void test_gap_restarts_debounce(void)
{
    hall_sensor_t s;

    hall_sensor_init(&s, 0U, 30U, 0U);
    CHECK(hall_sensor_feed(&s, 1U, 0U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 10U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 20U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 30U) == HALL_EV_FAR);

    /* 候选 NEAR 在 100 开始；131 才恢复采样（间隔 31 > 30）→ 丢弃旧候选。 */
    CHECK(hall_sensor_feed(&s, 0U, 100U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 131U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_feed(&s, 0U, 140U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 150U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 160U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_feed(&s, 0U, 161U) == HALL_EV_NEAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);

    /* 间隔恰为 debounce_ms 仍算连续采样，候选起点保留。 */
    hall_sensor_init(&s, 0U, 30U, 1000U);
    CHECK(hall_sensor_feed(&s, 1U, 1000U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 1010U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 1020U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 1030U) == HALL_EV_FAR);
    CHECK(hall_sensor_feed(&s, 0U, 1100U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 1130U) == HALL_EV_NEAR);

    /* UNKNOWN 期间长时间没采样，同样要重新计满窗口。 */
    hall_sensor_init(&s, 0U, 30U, 2000U);
    CHECK(hall_sensor_feed(&s, 1U, 2000U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 2100U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_feed(&s, 1U, 2110U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 2120U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 2129U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_feed(&s, 1U, 2130U) == HALL_EV_FAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
}

static void test_uint32_wrap(void)
{
    hall_sensor_t s;
    const uint32_t t0 = 0xFFFFFFF0U;

    hall_sensor_init(&s, 0U, 30U, t0);
    CHECK(hall_sensor_feed(&s, 1U, t0) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, t0 + 10U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, t0 + 20U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, t0 + 30U) == HALL_EV_FAR); /* 已回绕到 0xE */
    CHECK(s.stable_since_ms == 0x0000000EU);
    CHECK(hall_sensor_state_age_ms(&s, t0 + 40U) == 10U);

    hall_sensor_init(&s, 0U, 30U, t0);
    CHECK(hall_sensor_feed(&s, 0U, t0) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, t0 + 10U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, t0 + 20U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, t0 + 30U) == HALL_EV_NEAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
    CHECK(hall_sensor_feed(&s, 1U, 0x00000020U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 0x00000030U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 0x0000003EU) == HALL_EV_FAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_state_age_ms(&s, 0x00000052U) == 0x14U);
}

static void test_polarity_and_normalization(void)
{
    hall_sensor_t s;

    /* near_level=1：高电平为靠近，低电平为离开。 */
    hall_sensor_init(&s, 1U, 20U, 0U);
    CHECK(s.near_level == 1U);
    CHECK(hall_sensor_feed(&s, 1U, 0U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 20U) == HALL_EV_NEAR);
    CHECK(hall_sensor_feed(&s, 0U, 20U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 40U) == HALL_EV_FAR);

    /* 非 0/1 的输入电平：非 0 视为 1，不会当作第三个状态。 */
    hall_sensor_init(&s, 0U, 20U, 0U);
    CHECK(hall_sensor_feed(&s, 0xFFU, 0U) == HALL_EV_NONE);
    CHECK(s.raw_level == 1U);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_feed(&s, 0x02U, 10U) == HALL_EV_NONE);
    CHECK(s.raw_level == 1U);
    CHECK(hall_sensor_feed(&s, 0x02U, 20U) == HALL_EV_FAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);
    CHECK(hall_sensor_feed(&s, 0U, 40U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 60U) == HALL_EV_NEAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
}

static void test_debounce_boundaries(void)
{
    hall_sensor_t s;

    /* debounce 0：首次采样即进入状态；同态仍不重复。 */
    hall_sensor_init(&s, 0U, 0U, 5U);
    CHECK(hall_sensor_feed(&s, 1U, 5U) == HALL_EV_FAR);
    CHECK(hall_sensor_feed(&s, 0U, 5U) == HALL_EV_NEAR);
    CHECK(hall_sensor_feed(&s, 0U, 5U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 5U) == HALL_EV_FAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_FAR);

    /* debounce 1 ms。 */
    hall_sensor_init(&s, 0U, 1U, 0U);
    CHECK(hall_sensor_feed(&s, 1U, 0U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 1U, 1U) == HALL_EV_FAR);

    /* debounce 1000 ms：999 不够，1000 才确认。 */
    hall_sensor_init(&s, 0U, 1000U, 0U);
    CHECK(hall_sensor_feed(&s, 0U, 0U) == HALL_EV_NONE);
    CHECK(hall_sensor_feed(&s, 0U, 999U) == HALL_EV_NONE);
    CHECK(hall_sensor_state(&s) == HALL_STATE_UNKNOWN);
    CHECK(hall_sensor_feed(&s, 0U, 1000U) == HALL_EV_NEAR);
    CHECK(hall_sensor_state(&s) == HALL_STATE_NEAR);
}

static void test_random_sequence_invariants(void)
{
    hall_sensor_t s;
    uint32_t rng = 0x12345678U;
    uint32_t now = 0U;
    uint32_t events = 0U;
    int i;

    hall_sensor_init(&s, 0U, 30U, 0U);

    for (i = 0; i < 300; i++)
    {
        uint8_t raw;
        hall_state_t before;
        hall_event_t ev;

        rng = (rng * 1664525U) + 1013904223U;
        raw = (uint8_t)((rng >> 31) & 1U);

        /* 10 ms 常规采样，偶尔 25..88 ms 间隔（含超过去抖窗的丢样）。 */
        if (((rng >> 16) & 7U) == 0U)
        {
            now += 25U + ((rng >> 20) & 63U);
        }
        else
        {
            now += 10U;
        }

        before = hall_sensor_state(&s);
        ev = hall_sensor_feed(&s, raw, now);

        CHECK((ev == HALL_EV_NONE) || (ev == HALL_EV_NEAR) || (ev == HALL_EV_FAR));
        CHECK((hall_sensor_state(&s) == HALL_STATE_UNKNOWN) ||
              (hall_sensor_state(&s) == HALL_STATE_NEAR) ||
              (hall_sensor_state(&s) == HALL_STATE_FAR));

        if (ev == HALL_EV_NONE)
        {
            CHECK(hall_sensor_state(&s) == before);
        }
        else
        {
            CHECK(hall_sensor_state(&s) != before);
            CHECK(hall_sensor_state(&s) != HALL_STATE_UNKNOWN);
            CHECK(((ev == HALL_EV_NEAR) && (hall_sensor_state(&s) == HALL_STATE_NEAR)) ||
                  ((ev == HALL_EV_FAR) && (hall_sensor_state(&s) == HALL_STATE_FAR)));
            events++;
        }

        CHECK(s.raw_level == ((raw != 0U) ? 1U : 0U));
        if (hall_sensor_state(&s) != HALL_STATE_UNKNOWN)
        {
            CHECK(hall_sensor_state_age_ms(&s, now) == (uint32_t)(now - s.stable_since_ms));
        }
    }

    CHECK(events > 0U);
    CHECK(hall_sensor_state(&s) != HALL_STATE_UNKNOWN);
}

int main(void)
{
    test_init_and_null();
    test_first_state_requires_debounce();
    test_edges_and_no_duplicate();
    test_glitch_and_chatter();
    test_candidate_restart();
    test_gap_restarts_debounce();
    test_uint32_wrap();
    test_polarity_and_normalization();
    test_debounce_boundaries();
    test_random_sequence_invariants();

    printf("test_hall_sensor: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
