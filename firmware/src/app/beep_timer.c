#include <stddef.h>
#include "beep_timer.h"
#include "lock_deadline.h"

void beep_timer_init(beep_timer_t *t)
{
    if (t == NULL)
    {
        return;
    }
    t->deadline = 0U;
    t->active = 0U;
}

void beep_timer_start(beep_timer_t *t, uint32_t now, uint32_t duration)
{
    if (t == NULL)
    {
        return;
    }
    /* deadline 允许回绕到 0；是否到期只看 active，不再把 deadline 数值当哨兵。 */
    t->deadline = now + duration;
    t->active = 1U;
}

int beep_timer_is_active(const beep_timer_t *t)
{
    if (t == NULL)
    {
        return 0;
    }
    return (t->active != 0U) ? 1 : 0;
}

int beep_timer_expired(const beep_timer_t *t, uint32_t now)
{
    if ((t == NULL) || (t->active == 0U))
    {
        return 0;
    }
    return lock_deadline_expired(now, t->deadline);
}

void beep_timer_clear(beep_timer_t *t)
{
    if (t == NULL)
    {
        return;
    }
    t->active = 0U;
    t->deadline = 0U;
}
