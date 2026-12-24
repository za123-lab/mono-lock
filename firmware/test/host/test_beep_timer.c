/*
 * test_beep_timer.c — beep_timer 主机单元测试（gcc，无 HAL/RTOS）。
 * 覆盖：普通 29/30ms 边界；deadline 回绕到 0；零时长；clear 后永不到期；
 *       重复 start 重新计时；到期后不自动清 active；NULL 防御；与旧哨兵判定对照。
 */
#include <stdio.h>
#include <stdint.h>
#include "beep_timer.h"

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

/* 旧 h1_tasks.c 的关闭判定（仅用于对照，证明回归用例能区分新旧实现）。 */
static int old_sentinel_should_off(uint32_t now, uint32_t beep_until)
{
    return (beep_until != 0U) && ((int32_t)(now - beep_until) >= 0);
}

static void test_init(void)
{
    beep_timer_t t;

    t.deadline = 0x12345678U;
    t.active = 1U;
    beep_timer_init(&t);
    CHECK(t.deadline == 0U);
    CHECK(t.active == 0U);
    CHECK(beep_timer_is_active(&t) == 0);
    CHECK(beep_timer_expired(&t, 0U) == 0);
    CHECK(beep_timer_expired(&t, 0xFFFFFFFFU) == 0);
}

static void test_normal_boundary(void)
{
    beep_timer_t t;

    beep_timer_init(&t);
    beep_timer_start(&t, 1000U, 30U);
    CHECK(t.deadline == 1030U);
    CHECK(beep_timer_is_active(&t) == 1);
    CHECK(beep_timer_expired(&t, 1000U) == 0);
    CHECK(beep_timer_expired(&t, 1029U) == 0); /* 29ms：不得提前关闭 */
    CHECK(beep_timer_expired(&t, 1030U) == 1); /* 30ms：恰好到期 */
    CHECK(beep_timer_expired(&t, 1031U) == 1);
    CHECK(beep_timer_is_active(&t) == 1);      /* expired() 只判断，不自动清 active */
}

static void test_wrap_deadline_zero(void)
{
    beep_timer_t t;
    uint32_t now;

    /* now=0xFFFFFFE2，30 tick 后 deadline 恰为 0（旧哨兵会永久失效的场景）。 */
    beep_timer_init(&t);
    beep_timer_start(&t, 0xFFFFFFE2U, 30U);
    CHECK(t.deadline == 0U);
    CHECK(beep_timer_is_active(&t) == 1);

    now = 0xFFFFFFE2U;
    for (;;)
    {
        CHECK(beep_timer_expired(&t, now) == 0); /* 回绕前每一 tick 都未到期 */
        if (now == 0xFFFFFFFFU)
        {
            break;
        }
        now++;
    }

    CHECK(beep_timer_expired(&t, 0U) == 1); /* 回绕后 now==deadline==0 必须到期 */
    CHECK(beep_timer_expired(&t, 1U) == 1);
    CHECK(beep_timer_is_active(&t) == 1);

    /* 新旧对照：同一 deadline==0 场景，旧判定为 0（不关闭），新实现为 1（到期）。 */
    CHECK(old_sentinel_should_off(0U, 0U) == 0);
    CHECK(beep_timer_expired(&t, 0U) == 1);
    /* 对照：非零 deadline 时旧判定在 29/30ms 边界与正常语义一致，说明问题仅在哨兵。 */
    CHECK(old_sentinel_should_off(1029U, 1030U) == 0);
    CHECK(old_sentinel_should_off(1030U, 1030U) == 1);
}

static void test_zero_duration(void)
{
    beep_timer_t t;

    beep_timer_init(&t);
    beep_timer_start(&t, 5000U, 0U);
    CHECK(t.deadline == 5000U);
    CHECK(beep_timer_is_active(&t) == 1);
    CHECK(beep_timer_expired(&t, 4999U) == 0); /* 起点之前不算到期 */
    CHECK(beep_timer_expired(&t, 5000U) == 1); /* 零时长：起点即到期 */
    CHECK(beep_timer_is_active(&t) == 1);
}

static void test_clear(void)
{
    beep_timer_t t;

    beep_timer_init(&t);
    beep_timer_start(&t, 2000U, 30U);
    CHECK(beep_timer_expired(&t, 2030U) == 1);

    beep_timer_clear(&t);
    CHECK(t.active == 0U);
    CHECK(t.deadline == 0U);
    CHECK(beep_timer_is_active(&t) == 0);
    /* clear 后无论 now 为何值（含 deadline 本身、回绕点、远端未来）永不到期。 */
    CHECK(beep_timer_expired(&t, 0U) == 0);
    CHECK(beep_timer_expired(&t, 2000U) == 0);
    CHECK(beep_timer_expired(&t, 2030U) == 0);
    CHECK(beep_timer_expired(&t, 0xFFFFFFFFU) == 0);
    CHECK(beep_timer_expired(&t, 0x7FFFFFFFU) == 0);
    /* clear 后可重新 start。 */
    beep_timer_start(&t, 3000U, 30U);
    CHECK(beep_timer_is_active(&t) == 1);
    CHECK(beep_timer_expired(&t, 3029U) == 0);
    CHECK(beep_timer_expired(&t, 3030U) == 1);
}

static void test_restart(void)
{
    beep_timer_t t;

    /* 未到期时重复 start：旧截止点不再生效，从新 now 起算 30ms。 */
    beep_timer_init(&t);
    beep_timer_start(&t, 100U, 30U);
    CHECK(t.deadline == 130U);
    CHECK(beep_timer_expired(&t, 120U) == 0);

    beep_timer_start(&t, 120U, 30U);
    CHECK(t.deadline == 150U);
    CHECK(beep_timer_expired(&t, 130U) == 0); /* 旧截止点 130 不得触发 */
    CHECK(beep_timer_expired(&t, 149U) == 0);
    CHECK(beep_timer_expired(&t, 150U) == 1);

    /* 到期后（尚未 clear）重复 start：重新激活并重新计时。 */
    beep_timer_start(&t, 150U, 30U);
    CHECK(t.deadline == 180U);
    CHECK(beep_timer_expired(&t, 150U) == 0);
    CHECK(beep_timer_expired(&t, 179U) == 0);
    CHECK(beep_timer_expired(&t, 180U) == 1);

    /* 跨回绕的重复 start。 */
    beep_timer_start(&t, 0xFFFFFFF0U, 30U);
    CHECK(t.deadline == 0x0000000EU);
    CHECK(beep_timer_expired(&t, 0xFFFFFFF0U) == 0);

    beep_timer_start(&t, 0xFFFFFFFFU, 5U);
    CHECK(t.deadline == 4U);
    CHECK(beep_timer_expired(&t, 0xFFFFFFFFU) == 0);
    CHECK(beep_timer_expired(&t, 0U) == 0);
    CHECK(beep_timer_expired(&t, 3U) == 0);
    CHECK(beep_timer_expired(&t, 4U) == 1);
}

static void test_null_defensive(void)
{
    beep_timer_init(NULL);
    beep_timer_start(NULL, 0U, 30U);
    CHECK(beep_timer_is_active(NULL) == 0);
    CHECK(beep_timer_expired(NULL, 0U) == 0);
    beep_timer_clear(NULL);
}

int main(void)
{
    test_init();
    test_normal_boundary();
    test_wrap_deadline_zero();
    test_zero_duration();
    test_clear();
    test_restart();
    test_null_defensive();

    printf("test_beep_timer: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
