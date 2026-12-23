#include "lock_wait.h"

int lock_wait_expired(uint32_t now, uint32_t deadline)
{
    /* 有符号差值 >= 0 表示 now 已到达/越过 deadline（差值在 2^31 内有效）。 */
    return ( ( int32_t ) ( now - deadline ) >= 0 ) ? 1 : 0;
}

uint32_t lock_wait_ticks(uint32_t now, uint32_t deadline, uint32_t max_wait)
{
    int32_t diff = ( int32_t ) ( deadline - now );

    if (diff <= 0)
    {
        /* 已到期或已越过：不等待，交由调用方立即撤销。避免无符号下溢。 */
        return 0U;
    }

    if (( uint32_t ) diff > max_wait)
    {
        return max_wait;
    }

    return ( uint32_t ) diff;
}
