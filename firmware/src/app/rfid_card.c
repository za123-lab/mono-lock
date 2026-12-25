/*
 * RFID 卡在场状态机实现（纯 C）。语义与边界见 rfid_card.h。
 */
#include <stddef.h>
#include <string.h>
#include "rfid_card.h"

/* 相邻采样间隔超过该毫秒数才视为任务停顿并重置未确认候选（debounce 以帧数计，不能当毫秒用）。 */
#define RFID_CARD_GAP_RESET_MS 2000u

static void rfid_copy_uid(uint8_t *dst, const uint8_t *src, uint8_t len)
{
    uint8_t i;
    for (i = 0u; i < len; i++)
    {
        dst[i] = src[i];
    }
}

void rfid_card_init(rfid_card_t *s, uint8_t debounce_frames, uint32_t now_ms)
{
    if (s == NULL)
    {
        return;
    }
    s->state = (uint8_t)RFID_CARD_IDLE;
    s->present_debounce = (debounce_frames == 0u) ? 1u : debounce_frames;
    s->absent_debounce = (debounce_frames == 0u) ? 1u : debounce_frames;
    s->cand_present = 0u;
    s->cand_len = 0u;
    s->cand_cnt = 0u;
    s->cur_len = 0u;
    s->cur_since_ms = now_ms;
    s->last_feed_ms = now_ms;
    s->feed_valid = 0u;
    memset(s->cand_uid, 0, sizeof(s->cand_uid));
    memset(s->cur_uid, 0, sizeof(s->cur_uid));
}

void rfid_card_set_debounce(rfid_card_t *s, uint8_t present_frames, uint8_t absent_frames)
{
    if (s == NULL)
    {
        return;
    }
    s->present_debounce = (present_frames == 0u) ? 1u : present_frames;
    s->absent_debounce = (absent_frames == 0u) ? 1u : absent_frames;
}

/* 本帧观测是否与候选一致（present 相同且 UID 相同）。 */
static int rfid_same_as_candidate(const rfid_card_t *s, uint8_t present,
                                  const uint8_t *uid, uint8_t uid_len)
{
    if ((s->cand_present != 0u) != (present != 0u))
    {
        return 0;
    }
    if (present == 0u)
    {
        return 1; /* 都无卡 */
    }
    if (s->cand_len != uid_len)
    {
        return 0;
    }
    return (memcmp(s->cand_uid, uid, uid_len) == 0) ? 1 : 0;
}

rfid_event_t rfid_card_feed(rfid_card_t *s, uint8_t present,
                            const uint8_t *uid, uint8_t uid_len, uint32_t now_ms)
{
    uint8_t p;
    uint8_t len = 0u;

    if (s == NULL)
    {
        return RFID_EV_NONE;
    }

    p = (present != 0u) ? 1u : 0u;
    if ((p != 0u) && (uid != NULL) && (uid_len > 0u) && (uid_len <= RFID_CARD_UID_MAX))
    {
        len = uid_len;
    }
    else
    {
        p = 0u; /* UID 非法时视为无卡，避免把无效数据当有效卡 */
    }

    /*
     * 任务停顿：相邻采样间隔超过 RFID_CARD_GAP_RESET_MS 毫秒才视为停顿并重置未确认候选
     * （debounce 以“帧数”计，不能直接当毫秒用）。正常 100ms 采样不会触发，避免每帧清零。
     */
    if ((s->feed_valid != 0u) && ((uint32_t)(now_ms - s->last_feed_ms) > RFID_CARD_GAP_RESET_MS))
    {
        s->cand_cnt = 0u;
    }
    s->feed_valid = 1u;
    s->last_feed_ms = now_ms;

    /* 更新候选：一致则累加，不一致则以本帧重建候选。 */
    if ((s->cand_cnt != 0u) && (rfid_same_as_candidate(s, p, uid, len) != 0))
    {
        if (s->cand_cnt < 0xFFu)
        {
            s->cand_cnt++;
        }
    }
    else
    {
        s->cand_present = p;
        s->cand_len = len;
        if (len > 0u)
        {
            rfid_copy_uid(s->cand_uid, uid, len);
        }
        s->cand_cnt = 1u;
    }

    {
        uint8_t need = (s->cand_present != 0u) ? s->present_debounce : s->absent_debounce;
        if (s->cand_cnt < need)
        {
            return RFID_EV_NONE; /* 尚未稳定 */
        }
    }

    /* 候选已稳定：与当前态比较，决定是否切换并报事件。 */
    if (s->cand_present != 0u)
    {
        int changed = (s->state != (uint8_t)RFID_CARD_PRESENT) ||
                      (s->cur_len != s->cand_len) ||
                      (memcmp(s->cur_uid, s->cand_uid, s->cand_len) != 0);
        if (changed != 0)
        {
            s->state = (uint8_t)RFID_CARD_PRESENT;
            s->cur_len = s->cand_len;
            rfid_copy_uid(s->cur_uid, s->cand_uid, s->cand_len);
            s->cur_since_ms = now_ms;
            return RFID_EV_PRESENT;
        }
        return RFID_EV_NONE; /* 同卡保持：不重复报 */
    }

    /* 稳定无卡分支。 */
    if (s->state == (uint8_t)RFID_CARD_PRESENT)
    {
        s->state = (uint8_t)RFID_CARD_IDLE;
        s->cur_len = 0u;
        s->cur_since_ms = now_ms;
        return RFID_EV_REMOVED;
    }
    return RFID_EV_NONE;
}

rfid_card_state_t rfid_card_state(const rfid_card_t *s)
{
    if (s == NULL)
    {
        return RFID_CARD_IDLE;
    }
    return (rfid_card_state_t)s->state;
}

uint8_t rfid_card_uid(const rfid_card_t *s, uint8_t out[RFID_CARD_UID_MAX])
{
    if ((s == NULL) || (out == NULL) || (s->state != (uint8_t)RFID_CARD_PRESENT))
    {
        return 0u;
    }
    rfid_copy_uid(out, s->cur_uid, s->cur_len);
    return s->cur_len;
}

uint32_t rfid_card_state_age_ms(const rfid_card_t *s, uint32_t now_ms)
{
    if (s == NULL)
    {
        return 0u;
    }
    return (uint32_t)(now_ms - s->cur_since_ms);
}
