#if defined(LOCK_INTEG) || defined(LOCK_AUTH_HOST_TEST)
/*
 * 统一认证与开锁状态机实现（纯 C）。语义见 lock_auth.h。
 */
#include <stddef.h>
#include "lock_auth.h"

static int la_expired(uint32_t now_ms, uint32_t deadline_ms)
{
    /* 有符号差值 >= 0 表示到点；|now-deadline| < 2^31 时对回绕安全。 */
    return ((int32_t)(now_ms - deadline_ms)) >= 0 ? 1 : 0;
}

static void la_to_idle(lock_auth_t *a)
{
    a->state = (uint8_t)LOCK_AUTH_STATE_IDLE;
    a->deadline_ms = 0u;
}

void lock_auth_init(lock_auth_t *a, uint32_t now_ms)
{
    if (a == NULL)
    {
        return;
    }
    a->state = (uint8_t)LOCK_AUTH_STATE_IDLE;
    a->fail_count = 0u;
    a->deadline_ms = 0u;
    a->unlock_count = 0u;
    a->deny_count = 0u;
    a->lockout_count = 0u;
    (void)now_ms;
}

int lock_auth_tick(lock_auth_t *a, uint32_t now_ms)
{
    if (a == NULL)
    {
        return 0;
    }
    if (a->state == (uint8_t)LOCK_AUTH_STATE_IDLE)
    {
        return 0;
    }
    if (la_expired(now_ms, a->deadline_ms) != 0)
    {
        if (a->state == (uint8_t)LOCK_AUTH_STATE_LOCKOUT)
        {
            a->fail_count = 0u; /* 锁定到期清空连续失败计数 */
        }
        la_to_idle(a);
        return 1;
    }
    return 0;
}

int lock_auth_attempt(lock_auth_t *a, lock_auth_method_t method,
                      int credential_ok, uint32_t now_ms)
{
    (void)method;

    if (a == NULL)
    {
        return 0;
    }
    (void)lock_auth_tick(a, now_ms); /* 先结算到期，再判定本次 */

    if (a->state == (uint8_t)LOCK_AUTH_STATE_LOCKOUT)
    {
        a->deny_count++;
        return 0; /* 锁定期拒绝一切尝试 */
    }

    if (credential_ok != 0)
    {
        a->fail_count = 0u; /* 成功即清零连续失败 */
        if (a->state == (uint8_t)LOCK_AUTH_STATE_UNLOCKED)
        {
            return 0; /* 解锁窗口内重复成功：不续期、不重复触发开锁 */
        }
        a->state = (uint8_t)LOCK_AUTH_STATE_UNLOCKED;
        a->deadline_ms = now_ms + LOCK_AUTH_UNLOCK_HOLD_MS;
        a->unlock_count++;
        return 1;
    }

    /* 失败 */
    a->deny_count++;
    if (a->state == (uint8_t)LOCK_AUTH_STATE_UNLOCKED)
    {
        /* 已开锁窗口内的失败请求按忽略处理，不打断本次开锁 */
        return 0;
    }
    if (a->fail_count < 255u)
    {
        a->fail_count++;
    }
    if (a->fail_count >= LOCK_AUTH_MAX_FAILS)
    {
        a->state = (uint8_t)LOCK_AUTH_STATE_LOCKOUT;
        a->deadline_ms = now_ms + LOCK_AUTH_LOCKOUT_MS;
        a->lockout_count++;
        return 0;
    }
    a->state = (uint8_t)LOCK_AUTH_STATE_DENIED;
    a->deadline_ms = now_ms + LOCK_AUTH_DENY_HOLD_MS;
    return 0;
}

lock_auth_state_t lock_auth_state(const lock_auth_t *a)
{
    return (a == NULL) ? LOCK_AUTH_STATE_IDLE : (lock_auth_state_t)a->state;
}

uint8_t lock_auth_fail_count(const lock_auth_t *a)
{
    return (a == NULL) ? 0u : a->fail_count;
}

int lock_auth_is_locked_out(const lock_auth_t *a)
{
    return (a != NULL) && (a->state == (uint8_t)LOCK_AUTH_STATE_LOCKOUT) ? 1 : 0;
}
#endif
