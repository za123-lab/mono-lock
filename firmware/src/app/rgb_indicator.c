/*
 * M2 RGB 状态指示灯逻辑实现（纯 C）。语义与边界见 rgb_indicator.h。
 */
#include <stddef.h>
#include "rgb_indicator.h"

rgb_color_t rgb_state_color(rgb_state_t state)
{
    switch (state)
    {
        case RGB_ST_IDLE:
            return RGB_COLOR_RED;     /* 待机/锁定 */
        case RGB_ST_AUTH:
            return RGB_COLOR_RED;     /* 认证中 */
        case RGB_ST_UNLOCKED:
            return RGB_COLOR_GREEN;   /* 开锁 */
        case RGB_ST_DENIED:
            return RGB_COLOR_RED;     /* 拒绝 */
        case RGB_ST_ADMIN:
            return RGB_COLOR_CYAN;    /* 录入/管理：蓝+绿 */
        case RGB_ST_ERROR:
            return RGB_COLOR_OFF;     /* 异常退回板载灯 */
        default:
            return RGB_COLOR_OFF;
    }
}

void rgb_indicator_init(rgb_indicator_t *ind, rgb_state_t state, uint8_t blink,
                        uint32_t period_ms, uint32_t now_ms)
{
    if (ind == NULL)
    {
        return;
    }
    ind->state = state;
    ind->blink = (blink != 0U) ? 1U : 0U;
    ind->period_ms = period_ms;
    ind->last_ms = now_ms;
    ind->phase_on = 1U;
}

void rgb_indicator_set(rgb_indicator_t *ind, rgb_state_t state, uint8_t blink,
                       uint32_t period_ms, uint32_t now_ms)
{
    if (ind == NULL)
    {
        return;
    }
    ind->state = state;
    ind->blink = (blink != 0U) ? 1U : 0U;
    ind->period_ms = period_ms;
    ind->last_ms = now_ms;
    ind->phase_on = 1U;
}

rgb_color_t rgb_indicator_tick(rgb_indicator_t *ind, uint32_t now_ms)
{
    rgb_color_t base;
    uint32_t half;
    uint32_t elapsed;

    if (ind == NULL)
    {
        return RGB_COLOR_OFF;
    }
    base = rgb_state_color(ind->state);
    if ((ind->blink == 0U) || (ind->period_ms == 0U) || (base == RGB_COLOR_OFF))
    {
        return base;
    }
    half = ind->period_ms / 2U;
    if (half == 0U)
    {
        return base;
    }
    elapsed = (uint32_t)(now_ms - ind->last_ms);
    ind->phase_on = ((elapsed % ind->period_ms) < half) ? 1U : 0U;
    return (ind->phase_on != 0U) ? base : RGB_COLOR_OFF;
}
