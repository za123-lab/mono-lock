/*
 * test_lock_auth.c — 统一认证与开锁状态机主机单元测试（gcc，无 HAL/RTOS）。
 * 覆盖：初始待机；成功 5s 回锁；解锁窗口内重复成功不续期；单次失败 2s 回待机（保留失败计数）；
 *       连续 5 次失败进入 60s 锁定且锁定期拒绝；锁定到期清空计数；失败 4 次后成功清零。
 */
#include <stdio.h>
#include <stdint.h>
#include "lock_auth.h"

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

static void test_init(void)
{
    lock_auth_t a;

    a.state = 9u;
    a.fail_count = 9u;
    a.deadline_ms = 123u;
    lock_auth_init(&a, 1000u);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_IDLE);
    CHECK(lock_auth_fail_count(&a) == 0u);
    CHECK(lock_auth_is_locked_out(&a) == 0);
    CHECK(a.unlock_count == 0u);
}

static void test_success_unlock_hold(void)
{
    lock_auth_t a;
    uint32_t dl;

    lock_auth_init(&a, 1000u);
    /* 成功 → 触发一次开锁动作，进入 UNLOCKED。 */
    CHECK(lock_auth_attempt(&a, LOCK_AUTH_METHOD_PIN, 1, 1000u) == 1);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_UNLOCKED);
    CHECK(a.unlock_count == 1u);
    dl = a.deadline_ms;
    CHECK(dl == 1000u + LOCK_AUTH_UNLOCK_HOLD_MS);

    /* 窗口内未到期：tick 不迁移。 */
    CHECK(lock_auth_tick(&a, 1000u + LOCK_AUTH_UNLOCK_HOLD_MS - 1u) == 0);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_UNLOCKED);

    /* 窗口内重复成功：返回 0 且不续期（deadline 不变）。 */
    CHECK(lock_auth_attempt(&a, LOCK_AUTH_METHOD_CARD, 1, 1000u + 1000u) == 0);
    CHECK(a.deadline_ms == dl);
    CHECK(a.unlock_count == 1u);

    /* 到达 5s：tick 迁移回 IDLE。 */
    CHECK(lock_auth_tick(&a, 1000u + LOCK_AUTH_UNLOCK_HOLD_MS) == 1);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_IDLE);
}

static void test_single_fail_deny(void)
{
    lock_auth_t a;

    lock_auth_init(&a, 0u);
    CHECK(lock_auth_attempt(&a, LOCK_AUTH_METHOD_PIN, 0, 0u) == 0);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_DENIED);
    CHECK(lock_auth_fail_count(&a) == 1u);

    /* 2s 内仍是 DENIED；到点回 IDLE，但失败计数保留（连续失败跨 DENIED 累计）。 */
    CHECK(lock_auth_tick(&a, LOCK_AUTH_DENY_HOLD_MS - 1u) == 0);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_DENIED);
    CHECK(lock_auth_tick(&a, LOCK_AUTH_DENY_HOLD_MS) == 1);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_IDLE);
    CHECK(lock_auth_fail_count(&a) == 1u);
}

static void test_five_fails_lockout(void)
{
    lock_auth_t a;
    uint32_t now = 0u;
    int i;

    lock_auth_init(&a, now);
    for (i = 0; i < 4; i++)
    {
        now += 100u; /* 每次间隔 100ms < 2s，保持 DENIED 累计 */
        CHECK(lock_auth_attempt(&a, LOCK_AUTH_METHOD_FINGER, 0, now) == 0);
        CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_DENIED);
    }
    CHECK(lock_auth_fail_count(&a) == 4u);

    now += 100u;
    CHECK(lock_auth_attempt(&a, LOCK_AUTH_METHOD_FINGER, 0, now) == 0);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_LOCKOUT); /* 第 5 次进入锁定 */
    CHECK(lock_auth_is_locked_out(&a) == 1);
    CHECK(a.lockout_count == 1u);

    /* 锁定期：即使凭据正确也拒绝（返回 0，状态不变，deny 增加）。 */
    {
        uint32_t deny_before = a.deny_count;
        CHECK(lock_auth_attempt(&a, LOCK_AUTH_METHOD_PIN, 1, now + 1000u) == 0);
        CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_LOCKOUT);
        CHECK(a.deny_count == deny_before + 1u);
    }

    /* 60s 内仍锁定；到期回 IDLE 且清空失败计数。 */
    CHECK(lock_auth_tick(&a, now + LOCK_AUTH_LOCKOUT_MS - 1u) == 0);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_LOCKOUT);
    CHECK(lock_auth_tick(&a, now + LOCK_AUTH_LOCKOUT_MS) == 1);
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_IDLE);
    CHECK(lock_auth_fail_count(&a) == 0u);
}

static void test_success_resets_fails(void)
{
    lock_auth_t a;
    uint32_t now = 0u;
    int i;

    lock_auth_init(&a, now);
    for (i = 0; i < 4; i++)
    {
        now += 100u;
        (void)lock_auth_attempt(&a, LOCK_AUTH_METHOD_PIN, 0, now);
    }
    CHECK(lock_auth_fail_count(&a) == 4u);

    now += 100u;
    CHECK(lock_auth_attempt(&a, LOCK_AUTH_METHOD_PIN, 1, now) == 1); /* 成功后清零 */
    CHECK(lock_auth_state(&a) == LOCK_AUTH_STATE_UNLOCKED);
    CHECK(lock_auth_fail_count(&a) == 0u);
}

int main(void)
{
    test_init();
    test_success_unlock_hold();
    test_single_fail_deny();
    test_five_fails_lockout();
    test_success_resets_fails();

    printf("test_lock_auth: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
