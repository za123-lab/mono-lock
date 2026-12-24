#include <stddef.h>
#include "keypad_matrix.h"

/* 行优先：index = row*4 + col。 */
static const uint8_t s_key_table[16] = {
    KEYPAD_KEY_1, KEYPAD_KEY_2, KEYPAD_KEY_3, KEYPAD_KEY_A,
    KEYPAD_KEY_4, KEYPAD_KEY_5, KEYPAD_KEY_6, KEYPAD_KEY_B,
    KEYPAD_KEY_7, KEYPAD_KEY_8, KEYPAD_KEY_9, KEYPAD_KEY_C,
    KEYPAD_KEY_STAR, KEYPAD_KEY_0, KEYPAD_KEY_HASH, KEYPAD_KEY_D
};

static uint8_t popcount16(uint16_t v)
{
    uint8_t n = 0U;

    while (v != 0U)
    {
        v = (uint16_t)(v & (uint16_t)(v - 1U));
        n++;
    }
    return n;
}

static uint8_t first_key_of_mask(uint16_t mask)
{
    uint8_t idx;

    for (idx = 0U; idx < 16U; idx++)
    {
        if ((mask & (uint16_t)(1U << idx)) != 0U)
        {
            return idx;
        }
    }
    return 0U;
}

void keypad_matrix_init(keypad_matrix_t *m)
{
    if (m == NULL)
    {
        return;
    }
    m->stable_mask = 0U;
    m->cand_mask = 0U;
    m->cand_count = 0U;
    m->locked = 0U;
    m->active_key = KEYPAD_KEY_NONE;
}

uint8_t keypad_matrix_lookup(uint8_t row, uint8_t col)
{
    if ((row >= 4U) || (col >= 4U))
    {
        return KEYPAD_KEY_NONE;
    }
    return s_key_table[(uint32_t)row * 4U + (uint32_t)col];
}

int keypad_matrix_is_ghost(uint16_t mask)
{
    uint8_t r1;
    uint8_t r2;
    uint8_t c1;
    uint8_t c2;

    for (r1 = 0U; r1 < 4U; r1++)
    {
        for (r2 = (uint8_t)(r1 + 1U); r2 < 4U; r2++)
        {
            for (c1 = 0U; c1 < 4U; c1++)
            {
                for (c2 = (uint8_t)(c1 + 1U); c2 < 4U; c2++)
                {
                    uint16_t rect = (uint16_t)((1U << (r1 * 4U + c1)) |
                                               (1U << (r1 * 4U + c2)) |
                                               (1U << (r2 * 4U + c1)) |
                                               (1U << (r2 * 4U + c2)));
                    if ((mask & rect) == rect)
                    {
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

static void emit(keypad_events_t *out, keypad_event_type_t type, uint8_t key)
{
    if ((out != NULL) && (out->count < KEYPAD_EVENT_MAX))
    {
        out->ev[out->count].type = type;
        out->ev[out->count].key = key;
        out->count++;
    }
}

uint8_t keypad_matrix_held(const keypad_matrix_t *m)
{
    if (m == NULL)
    {
        return KEYPAD_KEY_NONE;
    }
    if (m->locked != 0U)
    {
        return KEYPAD_KEY_MULTI;
    }
    return m->active_key;
}

void keypad_matrix_feed(keypad_matrix_t *m, uint16_t raw_mask, keypad_events_t *out)
{
    uint8_t prev_key;
    uint8_t new_count;
    uint8_t new_key;

    if (out != NULL)
    {
        out->count = 0U;
    }
    if (m == NULL)
    {
        return;
    }

    /* 整帧消抖：连续 N 帧相同才替换稳定掩码。 */
    if (raw_mask == m->cand_mask)
    {
        if (m->cand_count < 0xFFU)
        {
            m->cand_count++;
        }
    }
    else
    {
        m->cand_mask = raw_mask;
        m->cand_count = 1U;
    }
    if ((m->cand_count < KEYPAD_DEBOUNCE_FRAMES) || (m->cand_mask == m->stable_mask))
    {
        return;
    }

    prev_key = m->active_key;
    m->stable_mask = m->cand_mask;
    new_count = popcount16(m->stable_mask);

    if (new_count == 0U)
    {
        m->locked = 0U;
        m->active_key = KEYPAD_KEY_NONE;
        if (prev_key != KEYPAD_KEY_NONE)
        {
            emit(out, KEYPAD_EV_RELEASE, prev_key);
        }
        return;
    }

    if (new_count >= 2U)
    {
        /* 多键或鬼键：全部拒收，锁出到全释放。 */
        m->active_key = KEYPAD_KEY_NONE;
        if (prev_key != KEYPAD_KEY_NONE)
        {
            emit(out, KEYPAD_EV_RELEASE, prev_key);
        }
        if (m->locked == 0U)
        {
            emit(out, KEYPAD_EV_REJECT, 0U);
        }
        m->locked = 1U;
        return;
    }

    /* 单键。 */
    if (m->locked != 0U)
    {
        return; /* 锁出期间不响应，直到整帧全释放。 */
    }
    new_key = s_key_table[first_key_of_mask(m->stable_mask)];
    if (prev_key == new_key)
    {
        return;
    }
    if (prev_key != KEYPAD_KEY_NONE)
    {
        emit(out, KEYPAD_EV_RELEASE, prev_key);
    }
    m->active_key = new_key;
    emit(out, KEYPAD_EV_PRESS, new_key);
}
