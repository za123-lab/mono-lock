#include <stddef.h>
#include "key_input.h"

static void clear_buffer(key_input_t *ki)
{
    ki->len = 0U;
}

static void clear_bytes(uint8_t *buf, uint8_t n)
{
    uint8_t i;

    for (i = 0U; i < n; i++)
    {
        buf[i] = 0U;
    }
}

static void fill_result(const key_input_t *ki, key_input_result_t *out,
                        key_input_event_t ev, uint8_t ev_len)
{
    if (out != NULL)
    {
        out->event = ev;
        out->mode = ki->mode;
        out->len = ev_len;
    }
}

void key_input_init(key_input_t *ki, uint32_t now_ms)
{
    if (ki == NULL)
    {
        return;
    }
    ki->mode = (uint8_t)KI_MODE_PIN;
    ki->len = 0U;
    clear_bytes(ki->digits, (uint8_t)KEY_INPUT_BUF_MAX);
    ki->submit_len = 0U;
    clear_bytes(ki->submit_digits, (uint8_t)KEY_INPUT_BUF_MAX);
    ki->prev_key = (uint8_t)KEYPAD_KEY_NONE;
    ki->press_active = 0U;
    ki->long_fired = 0U;
    ki->multi = 0U;
    ki->overflow = 0U;
    ki->press_start_ms = now_ms;
    ki->last_activity_ms = now_ms;
}

uint8_t key_input_len(const key_input_t *ki)
{
    return (ki != NULL) ? ki->len : 0U;
}

uint8_t key_input_mode(const key_input_t *ki)
{
    return (ki != NULL) ? ki->mode : (uint8_t)KI_MODE_PIN;
}

int key_input_take_submit(key_input_t *ki, uint8_t *out_digits, uint8_t cap)
{
    uint8_t n;
    uint8_t i;
    int ret;

    if ((ki == NULL) || (ki->submit_len == 0U))
    {
        return 0;
    }
    n = ki->submit_len;
    if ((out_digits == NULL) || (cap < n))
    {
        ret = -1;
    }
    else
    {
        for (i = 0U; i < n; i++)
        {
            out_digits[i] = ki->submit_digits[i];
        }
        ret = (int)n;
    }
    clear_bytes(ki->submit_digits, (uint8_t)KEY_INPUT_BUF_MAX);
    ki->submit_len = 0U;
    return ret;
}

static key_input_event_t handle_new_key(key_input_t *ki, uint8_t key,
                                        uint8_t *ev_len, uint8_t *submit_len)
{
    key_input_event_t ev = KI_EV_NONE;

    *ev_len = ki->len;

    if (key <= (uint8_t)KEYPAD_KEY_9) /* key 无符号，下界 0 恒满足 */
    {
        if (ki->mode != (uint8_t)KI_MODE_PIN)
        {
            /* 任意模式下直接输数字进入 PIN：先清空原模式残留与溢出状态。 */
            ki->mode = (uint8_t)KI_MODE_PIN;
            clear_buffer(ki);
            ki->overflow = 0U;
        }
        if (ki->len < (uint8_t)KEY_INPUT_BUF_MAX)
        {
            ki->digits[ki->len] = key;
            ki->len++;
            ev = KI_EV_APPEND;
        }
        else
        {
            /* 第 17 位起锁存溢出：后续退格不解除，提交整次拒绝。 */
            ki->overflow = 1U;
            ev = KI_EV_FULL;
        }
        *ev_len = ki->len;
    }
    else if ((key == (uint8_t)KEYPAD_KEY_A) || (key == (uint8_t)KEYPAD_KEY_B) ||
             (key == (uint8_t)KEYPAD_KEY_C))
    {
        if (key == (uint8_t)KEYPAD_KEY_A)
        {
            ki->mode = (uint8_t)KI_MODE_PIN;
        }
        else if (key == (uint8_t)KEYPAD_KEY_B)
        {
            ki->mode = (uint8_t)KI_MODE_FINGER;
        }
        else
        {
            ki->mode = (uint8_t)KI_MODE_CARD;
        }
        clear_buffer(ki);
        ki->overflow = 0U;
        ev = KI_EV_MODE;
        *ev_len = 0U;
    }
    else if (key == (uint8_t)KEYPAD_KEY_D)
    {
        ev = KI_EV_REPLAY;
    }
    else if (key == (uint8_t)KEYPAD_KEY_HASH)
    {
        if (ki->overflow != 0U)
        {
            /* 溢出锁存：整次拒绝并清空，不向提交槽写入任何截断前缀。 */
            ki->overflow = 0U;
            clear_bytes(&ki->digits[0], (uint8_t)KEY_INPUT_BUF_MAX);
            clear_buffer(ki);
            ki->submit_len = 0U;
            *submit_len = 0U;
            ev = KI_EV_SUBMIT;
            *ev_len = 0U;
        }
        else if (ki->len > 0U)
        {
            uint8_t i;

            for (i = 0U; i < ki->len; i++)
            {
                ki->submit_digits[i] = ki->digits[i];
            }
            ki->submit_len = ki->len;
            *submit_len = ki->len;
            clear_buffer(ki);
            /* 编辑缓冲清零；旧提交槽剩余字节也在 clear 时一并处理。 */
            clear_bytes(&ki->digits[0], (uint8_t)KEY_INPUT_BUF_MAX);
            ev = KI_EV_SUBMIT;
            *ev_len = *submit_len;
        }
    }
    return ev;
}

key_input_event_t key_input_tick(key_input_t *ki, uint8_t held_key, uint32_t now_ms,
                                 key_input_result_t *out)
{
    key_input_event_t ev = KI_EV_NONE;
    uint8_t ev_len;
    uint8_t submit_len = 0U;
    uint8_t timed_out = 0U;

    if (ki == NULL)
    {
        if (out != NULL)
        {
            out->event = KI_EV_NONE;
            out->mode = (uint8_t)KI_MODE_PIN;
            out->len = 0U;
        }
        return KI_EV_NONE;
    }

    /* 1) 空闲 15 s：清空编辑缓冲并记一次超时；同时清除溢出锁存。 */
    if (((ki->len > 0U) || (ki->overflow != 0U)) &&
        ((uint32_t)(now_ms - ki->last_activity_ms) >= (uint32_t)KEY_INPUT_IDLE_MS))
    {
        clear_bytes(&ki->digits[0], ki->len);
        clear_buffer(ki);
        ki->overflow = 0U;
        timed_out = 1U;
    }
    ev_len = ki->len;

    /* 2) 多键/鬼键：拒收并锁出，直到全松。 */
    if (held_key == (uint8_t)KEYPAD_KEY_MULTI)
    {
        ki->press_active = 0U;
        ki->long_fired = 0U;
        if (ki->multi == 0U)
        {
            ki->multi = 1U;
            ki->last_activity_ms = now_ms;
            ev = KI_EV_REJECT_MULTI;
        }
        ki->prev_key = (uint8_t)KEYPAD_KEY_MULTI;
        fill_result(ki, out, (ev != KI_EV_NONE) ? ev : (timed_out ? KI_EV_TIMEOUT : KI_EV_NONE),
                    ki->len);
        return ((ev != KI_EV_NONE) ? ev : (timed_out ? KI_EV_TIMEOUT : KI_EV_NONE));
    }
    if (ki->multi != 0U)
    {
        if (held_key == (uint8_t)KEYPAD_KEY_NONE)
        {
            ki->multi = 0U;
            ki->press_active = 0U;
            ki->long_fired = 0U;
            ki->prev_key = (uint8_t)KEYPAD_KEY_NONE;
        }
        else
        {
            /* 未全松前继续锁出：不响应任何键。 */
            ki->prev_key = held_key;
        }
        ev = timed_out ? KI_EV_TIMEOUT : KI_EV_NONE;
        fill_result(ki, out, ev, ki->len);
        return ev;
    }

    /* 3) 同键保持：仅 * 长按判定。 */
    if (held_key == ki->prev_key)
    {
        if ((held_key == (uint8_t)KEYPAD_KEY_STAR) && (ki->press_active != 0U) &&
            (ki->long_fired == 0U) &&
            ((uint32_t)(now_ms - ki->press_start_ms) >= (uint32_t)KEY_INPUT_LONG_MS))
        {
            ki->long_fired = 1U;
            ki->mode = (uint8_t)KI_MODE_PIN;
            clear_bytes(&ki->digits[0], ki->len);
            clear_buffer(ki);
            ki->overflow = 0U;
            ki->last_activity_ms = now_ms;
            ev = KI_EV_CANCEL;
        }
        else
        {
            ev = timed_out ? KI_EV_TIMEOUT : KI_EV_NONE;
        }
        fill_result(ki, out, ev, ki->len);
        return ev;
    }

    /* 4) 键变化（按下/松开/换键）。任何键边沿都刷新活动时刻。 */
    ki->last_activity_ms = now_ms;

    /* 4a) 原键是 * 且未触发长按：按短按（退格）收尾（松开或直接换键）。 */
    if ((ki->prev_key == (uint8_t)KEYPAD_KEY_STAR) && (ki->press_active != 0U) &&
        (ki->long_fired == 0U))
    {
        if (ki->len > 0U)
        {
            ki->len--;
            ki->digits[ki->len] = 0U;
            ev = KI_EV_BACKSPACE;
            ev_len = ki->len;
        }
        /* 溢出锁存不因退格解除：截断前缀不得重新变为可提交有效输入。 */
    }
    ki->press_active = 0U;
    ki->long_fired = 0U;

    /* 4b) 新键处理。 */
    if (held_key == (uint8_t)KEYPAD_KEY_NONE)
    {
        /* 全松：保留 4a 的退格事件（若有）。 */
    }
    else if (held_key == (uint8_t)KEYPAD_KEY_STAR)
    {
        /* 开始跟踪 *：长短按在后续 tick 或松开时判定。 */
        ki->press_active = 1U;
        ki->long_fired = 0U;
        ki->press_start_ms = now_ms;
    }
    else
    {
        uint8_t len_from_key = ki->len;

        ev = handle_new_key(ki, held_key, &len_from_key, &submit_len);
        ev_len = (ev == KI_EV_SUBMIT) ? submit_len : len_from_key;
    }
    ki->prev_key = held_key;

    if ((ev == KI_EV_NONE) && (timed_out != 0U))
    {
        ev = KI_EV_TIMEOUT;
        ev_len = ki->len;
    }
    fill_result(ki, out, ev, ev_len);
    return ev;
}
