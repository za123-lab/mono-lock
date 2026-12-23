#include "lock_deadline.h"

int lock_deadline_expired(uint32_t now_ms, uint32_t deadline_ms)
{
    /* 有符号差值 >= 0 表示已到点；|now-deadline| 小于 2^31 时对回绕安全。 */
    return ( ( int32_t ) ( now_ms - deadline_ms ) >= 0 ) ? 1 : 0;
}

uint32_t lock_ms_to_ticks(uint32_t ms, uint32_t tick_hz)
{
    uint64_t num;

    if (tick_hz == 0U)
    {
        return 0U;
    }

    num = ( ( uint64_t ) ms * ( uint64_t ) tick_hz + 999U ) / 1000U;
    return ( uint32_t ) num;
}
