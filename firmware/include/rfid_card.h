/*
 * RFID 卡在场状态机（纯 C：无 HAL / RTOS / stdio）。
 *
 * 作用：把“每次轮询读到的卡是否在场 + UID”转成稳定的在场/离场事件，实现
 *   docs/17 §157 的「连续贴卡只报一次、移开再贴可重报、换卡识别、抖动不误报」。
 * 输入：每帧一次 rfid_card_feed(s, present, uid, uid_len, now_ms)。present=0 表示本帧未读到卡。
 * 去抖：present/absent 及 UID 变化都要连续 debounce_frames 帧一致才确认，避免瞬时毛刺误报。
 * 事件：
 *   RFID_EV_PRESENT = 从无卡变为有卡（或换了一张卡）且已稳定，携带 uid；
 *   RFID_EV_REMOVED = 从有卡变为无卡且已稳定。
 * 时间：只用 uint32 毫秒差（回绕安全）；仅在“任务停顿导致相邻采样间隔 > 去抖窗口”时丢弃未确认候选。
 */
#ifndef RFID_CARD_H
#define RFID_CARD_H

#include <stdint.h>

#define RFID_CARD_UID_MAX 10u

typedef enum
{
    RFID_EV_NONE = 0,
    RFID_EV_PRESENT = 1,
    RFID_EV_REMOVED = 2
} rfid_event_t;

typedef enum
{
    RFID_CARD_IDLE = 0,   /* 无卡在场 */
    RFID_CARD_PRESENT = 1 /* 有卡在场（已上报） */
} rfid_card_state_t;

typedef struct
{
    uint8_t state;          /* RFID_CARD_IDLE / RFID_CARD_PRESENT */
    uint8_t present_debounce; /* 确认“有卡”需要的连续一致帧数（>=1，调试期常设 1） */
    uint8_t absent_debounce;  /* 确认“离卡”需要的连续一致帧数（>=1，防误离） */
    uint8_t cand_present;   /* 候选：是否在场 */
    uint8_t cand_uid[RFID_CARD_UID_MAX];
    uint8_t cand_len;
    uint8_t cand_cnt;       /* 候选连续帧计数 */
    uint8_t cur_uid[RFID_CARD_UID_MAX];
    uint8_t cur_len;
    uint32_t cur_since_ms;  /* 当前稳定态起始时刻 */
    uint32_t last_feed_ms;
    uint8_t feed_valid;
} rfid_card_t;

void rfid_card_init(rfid_card_t *s, uint8_t debounce_frames, uint32_t now_ms);
/* 分别设置“有卡/离卡”确认帧数（有卡可设 1 便于静止快速识别，离卡设大避免误离）。 */
void rfid_card_set_debounce(rfid_card_t *s, uint8_t present_frames, uint8_t absent_frames);

/* 喂一帧观测，返回本帧产生的事件（RFID_EV_*）。uid 仅在 present!=0 且 uid_len∈1..10 时有效。 */
rfid_event_t rfid_card_feed(rfid_card_t *s, uint8_t present,
                            const uint8_t *uid, uint8_t uid_len, uint32_t now_ms);

rfid_card_state_t rfid_card_state(const rfid_card_t *s);
/* 当前在场 UID（state==PRESENT 时有效）；返回长度，0 表示无卡。 */
uint8_t rfid_card_uid(const rfid_card_t *s, uint8_t out[RFID_CARD_UID_MAX]);
uint32_t rfid_card_state_age_ms(const rfid_card_t *s, uint32_t now_ms);

#endif /* RFID_CARD_H */
