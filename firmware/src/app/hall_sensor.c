/*
 * M2 霍尔门磁 DOUT 状态机实现（纯 C）。语义与边界见 hall_sensor.h。
 */
#include <stddef.h>
#include "hall_sensor.h"

void hall_sensor_init(hall_sensor_t *s, uint8_t near_level, uint32_t debounce_ms,
                      uint32_t now_ms)
{
    if (s == NULL)
    {
        return;
    }

    s->debounce_ms = debounce_ms;
    s->candidate_since_ms = now_ms;
    s->stable_since_ms = now_ms;
    s->last_feed_ms = now_ms;
    s->near_level = (near_level != 0U) ? 1U : 0U;
    s->raw_level = 0U;
    s->state = (uint8_t)HALL_STATE_UNKNOWN;
    s->candidate_state = (uint8_t)HALL_STATE_UNKNOWN;
    s->candidate_valid = 0U;
    s->feed_valid = 0U;
}

hall_event_t hall_sensor_feed(hall_sensor_t *s, uint8_t raw_level, uint32_t now_ms)
{
    uint8_t raw;
    uint8_t target;

    if (s == NULL)
    {
        return HALL_EV_NONE;
    }

    raw = (raw_level != 0U) ? 1U : 0U;
    target = (raw == s->near_level) ? (uint8_t)HALL_STATE_NEAR
                                    : (uint8_t)HALL_STATE_FAR;
    s->raw_level = raw;

    /*
     * 任务停顿导致相邻采样超过一个去抖窗口：未确认候选可能只被旧样本“撑满”，
     * 丢弃它并从本次重新计时，避免仅凭一次恢复后的采样就改态。
     */
    if ((s->feed_valid != 0U) &&
        ((uint32_t)(now_ms - s->last_feed_ms) > s->debounce_ms))
    {
        s->candidate_valid = 0U;
    }
    s->feed_valid = 1U;
    s->last_feed_ms = now_ms;

    if ((s->candidate_valid == 0U) || (s->candidate_state != target))
    {
        s->candidate_state = target;
        s->candidate_since_ms = now_ms;
        s->candidate_valid = 1U;
    }

    /* 只有已确认态发生改变才回报；候选回到当前稳定态时不得重复报事件。 */
    if ((s->state != target) &&
        ((uint32_t)(now_ms - s->candidate_since_ms) >= s->debounce_ms))
    {
        s->state = target;
        s->stable_since_ms = now_ms;
        return (target == (uint8_t)HALL_STATE_NEAR) ? HALL_EV_NEAR : HALL_EV_FAR;
    }

    return HALL_EV_NONE;
}

hall_state_t hall_sensor_state(const hall_sensor_t *s)
{
    if (s == NULL)
    {
        return HALL_STATE_UNKNOWN;
    }
    return (hall_state_t)s->state;
}

uint32_t hall_sensor_state_age_ms(const hall_sensor_t *s, uint32_t now_ms)
{
    if ((s == NULL) || (s->state == (uint8_t)HALL_STATE_UNKNOWN))
    {
        return 0U;
    }
    return (uint32_t)(now_ms - s->stable_since_ms);
}
