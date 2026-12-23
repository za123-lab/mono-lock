/*
 * 主机侧单元测试：lock_deadline 纯 C 逻辑（native / WSL gcc）。
 * 通过标准 assert 断言，非空用例；覆盖 32 位毫秒回绕与毫秒->tick 向上取整。
 * 运行：见 tools/run-native-tests.sh
 */
#include <assert.h>
#include <stdio.h>
#include "lock_deadline.h"

int main(void)
{
    /* --- lock_deadline_expired：基本边界 --- */
    assert(lock_deadline_expired(4999U, 5000U) == 0); /* 未到点 */
    assert(lock_deadline_expired(5000U, 5000U) == 1); /* 恰好到点 */
    assert(lock_deadline_expired(5001U, 5000U) == 1); /* 已越过 */

    /* --- 回绕：deadline 在 now 之后且跨过 2^32 --- */
    {
        uint32_t now = 0xFFFFFF00U;       /* 接近回绕点 */
        uint32_t dl  = now + 5000U;       /* 回绕后的绝对期限 */

        assert(lock_deadline_expired(now, dl) == 0);
        assert(lock_deadline_expired((uint32_t)(now + 4999U), dl) == 0);
        assert(lock_deadline_expired(dl, dl) == 1);
        assert(lock_deadline_expired((uint32_t)(dl + 1U), dl) == 1);
    }

    /* --- 回绕：now 已在 deadline 之前（deadline 溢出的另一侧）--- */
    assert(lock_deadline_expired(0xFFFFFFFEU, 0x00000001U) == 0); /* now 尚早 */
    assert(lock_deadline_expired(0x00000001U, 0x00000000U) == 1); /* 刚越过 0 */

    /* --- lock_ms_to_ticks：1kHz 直通，向上取整 --- */
    assert(lock_ms_to_ticks(1U, 1000U) == 1U);
    assert(lock_ms_to_ticks(5U, 1000U) == 5U);
    assert(lock_ms_to_ticks(500U, 1000U) == 500U);

    /* --- lock_ms_to_ticks：非整除向上取整 --- */
    assert(lock_ms_to_ticks(1U, 8000U) == 8U);   /* 8 tick，不可舍入为 0 */
    assert(lock_ms_to_ticks(1U, 1U) == 1U);      /* 0.001 -> 向上 1 */
    assert(lock_ms_to_ticks(1000U, 8000U) == 8000U);

    /* --- lock_ms_to_ticks：tick_hz 为 0 时返回 0（防除零）--- */
    assert(lock_ms_to_ticks(1000U, 0U) == 0U);

    (void)printf("native lock_deadline tests PASS\n");
    return 0;
}