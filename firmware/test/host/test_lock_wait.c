/*
 * 主机单元测试：lock_wait 等待剩余时间计算（native / WSL gcc）。
 * 重点覆盖 cross-deadline（跨截止）与 32 位回绕，验证不再出现无符号下溢。
 */
#include <assert.h>
#include <stdio.h>
#include "lock_wait.h"

int main(void)
{
    /* --- lock_wait_expired 基本边界 --- */
    assert(lock_wait_expired(4999U, 5000U) == 0);
    assert(lock_wait_expired(5000U, 5000U) == 1);
    assert(lock_wait_expired(5001U, 5000U) == 1);

    /* --- lock_wait_ticks：正常剩余 + 上限裁剪 --- */
    assert(lock_wait_ticks(0U, 5000U, 10000U) == 5000U);
    assert(lock_wait_ticks(4800U, 5000U, 10000U) == 200U);
    assert(lock_wait_ticks(0U, 5000U, 200U) == 200U);   /* clamp 到 max_wait */
    assert(lock_wait_ticks(4900U, 5000U, 200U) == 100U);/* 剩余<max 用剩余 */

    /* --- lock_wait_ticks：已到期/越过返回 0（不下溢）--- */
    assert(lock_wait_ticks(5000U, 5000U, 200U) == 0U);
    assert(lock_wait_ticks(5001U, 5000U, 200U) == 0U);
    assert(lock_wait_ticks(60000U, 5000U, 200U) == 0U);

    /* --- 跨截止竞态：首次 4999、第二次 5001 的情形不得返回巨大值 --- */
    {
        uint32_t deadline = 5000U;
        assert(lock_wait_ticks(4999U, deadline, 100U) == 1U); /* 首次仍有 1 tick */
        assert(lock_wait_ticks(5001U, deadline, 100U) == 0U); /* 越过立即 0，非 0xFFFFFFFF */
    }

    /* --- 32 位回绕：deadline 在 now 之后并跨过 2^32 --- */
    {
        uint32_t now = 0xFFFFFF00U;      /* 接近回绕 */
        uint32_t dl  = now + 200U;       /* 回绕后的绝对时刻 */
        assert(lock_wait_expired(now, dl) == 0);
        assert(lock_wait_ticks(now, dl, 1000U) == 200U);
        assert(lock_wait_ticks((uint32_t)(now + 199U), dl, 1000U) == 1U);
        assert(lock_wait_ticks(dl, dl, 1000U) == 0U);
        assert(lock_wait_ticks((uint32_t)(dl + 1U), dl, 1000U) == 0U); /* 回绕后越过 */
    }

    /* --- max_wait 为 0 时返回 0（不阻塞）--- */
    assert(lock_wait_ticks(0U, 5000U, 0U) == 0U);

    (void)printf("native lock_wait tests PASS\n");
    return 0;
}
