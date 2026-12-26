/*
 * test_lock_alert_port.c — 整机适配层 lock_alert_port 主机测试（gcc，无 HAL/RTOS）。
 *
 * 与 test_lock_alert.c 的区别：本用例不直接构造 lock_alert_in_t，而是用「真实来源」
 * 驱动适配层——hall_sensor 去抖状态机、lock_auth 认证/锁定状态机、rtc_time 日历换算，
 * 验证适配层对接正确（尤其「靠近=开门」映射、5 s 回锁不清门态）并输出可复核时间线。
 *
 * 覆盖 docs/27 §5 C1~C4 与 docs/30 L3：
 *   C1 开门 5/29.999/30/60 s 与关门清除；5 s 自动回锁不清门态；同次久开只记一条；
 *      未知门态不报警；靠近=开门、远离=关门的映射。
 *   C2 混合五错（PIN/卡/指纹/PIN/卡）第 5 次才进入 60 s 锁定且只报一次；59.999 s 拒、
 *      60 s 恢复。
 *   C3 AUTO 夜间边界 21:59/22:00/06:59/07:00/时间未知；夜间久开保留提示(黄闪+事件)但无蜂鸣；
 *      夜间锁定仍红灯+三鸣、不受静音影响。
 *   C4 久开与第 5 次错误同拍：只响锁定节奏，久开计时继续；关门不解除锁定；到期恢复。
 *   另含 uint32 毫秒回绕（C1w）。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "lock_alert_port.h"
#include "hall_sensor.h"
#include "lock_auth.h"
#include "rtc_time.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do \
    { \
        g_checks++; \
        if (!(cond)) \
        { \
            g_failures++; \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

typedef struct
{
    const char *tag;
    lock_alert_port_t port;
    lock_auth_t auth;
    hall_sensor_t hall;
    uint32_t now;
    uint8_t raw;                 /* 当前霍尔原始电平：0=靠近(near_level=0)=开门；1=远离=关门 */
    lock_alert_port_out_t out;
    lock_alert_port_out_t prev;
    uint8_t has_prev;
    uint32_t beep_rises;
    uint32_t beep_falls;
    uint32_t releases;
    /* 事件 sink 捕获 */
    uint32_t ev_batches;
    uint16_t last_events;
    uint32_t last_ev_ms;
    uint32_t cnt_record;
    uint32_t cnt_remind;
    uint32_t cnt_lockout;
} prig_t;

static const char *rgb_name(lock_alert_rgb_t v)
{
    switch (v)
    {
    case LOCK_ALERT_RGB_NONE: return "NONE";
    case LOCK_ALERT_RGB_YELLOW_BLINK: return "YELLOW_BLINK";
    case LOCK_ALERT_RGB_RED: return "RED";
    default: return "?";
    }
}

static const char *owner_name(lock_alert_beep_owner_t v)
{
    switch (v)
    {
    case LOCK_ALERT_BEEP_NONE: return "NONE";
    case LOCK_ALERT_BEEP_DOOR_LONG: return "DOOR_LONG";
    case LOCK_ALERT_BEEP_LOCKOUT: return "LOCKOUT";
    default: return "?";
    }
}

static void on_event(void *ctx, uint16_t events, uint32_t now_ms)
{
    prig_t *r = (prig_t *)ctx;

    r->ev_batches++;
    r->last_events = events;
    r->last_ev_ms = now_ms;
    if ((events & (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECORD) != 0u) { r->cnt_record++; }
    if ((events & (uint16_t)LOCK_ALERT_EV_DOOR_REMIND) != 0u)      { r->cnt_remind++; }
    if ((events & (uint16_t)LOCK_ALERT_EV_LOCKOUT_ALARM) != 0u)    { r->cnt_lockout++; }
}

static void rig_print_timeline(const prig_t *r)
{
    const lock_alert_out_t *o = &r->out.lo;
    const lock_alert_out_t *p = &r->prev.lo;
    char lbl[64];
    int changed;

    if (r->has_prev == 0u)
    {
        changed = 1;
    }
    else
    {
        changed = (o->events != 0u) ||
                  (o->rgb != p->rgb) ||
                  (o->beep_owner != p->beep_owner) ||
                  (o->beep_on != p->beep_on) ||
                  (o->dnd_silenced != p->dnd_silenced) ||
                  (o->door_long_active != p->door_long_active) ||
                  (o->lockout_active != p->lockout_active) ||
                  (o->long_open_events != p->long_open_events) ||
                  (o->reminder_events != p->reminder_events) ||
                  (o->lockout_events != p->lockout_events) ||
                  (r->out.beep_release != r->prev.beep_release);
    }
    if (!changed)
    {
        return;
    }

    if (lock_alert_port_events_label(o->events, lbl, sizeof(lbl)) < 0)
    {
        lbl[0] = '?'; lbl[1] = '\0';
    }
    if (lbl[0] == '\0')
    {
        lbl[0] = '-'; lbl[1] = '\0';
    }

    printf("[%s] t=%lu door=%s dnd=%u rgb=%-12s beep=%s owner=%-9s rel=%u norm=%u long=%u lock=%u ev=%s rem=%lu longEv=%lu lockEv=%lu\n",
           r->tag, (unsigned long)r->now,
           (r->out.door_known == 0u) ? "unknown" : ((r->out.door_open != 0u) ? "open" : "closed"),
           (unsigned)o->dnd_silenced, rgb_name(o->rgb),
           (o->beep_on != 0u) ? "ON" : "off", owner_name(o->beep_owner),
           (unsigned)r->out.beep_release, (unsigned)r->out.normal_allowed,
           (unsigned)o->door_long_active, (unsigned)o->lockout_active, lbl,
           (unsigned long)o->reminder_events, (unsigned long)o->long_open_events,
           (unsigned long)o->lockout_events);
}

static void rig_init(prig_t *r, const char *tag, uint32_t start_now)
{
    memset(r, 0, sizeof(*r));
    r->tag = tag;
    r->now = start_now;
    r->raw = 1u; /* 初始为关门稳态（远离），首次 tick 前 feed */
    hall_sensor_init(&r->hall, 0u, 0u, start_now); /* near_level=0：0=靠近=开门；debounce=0 测试立即判定 */
    lock_auth_init(&r->auth, start_now);
    lock_alert_port_init(&r->port, start_now);
    lock_alert_port_bind_sources(&r->port, &r->hall, &r->auth);
    lock_alert_port_set_time_of_day(&r->port, 1u, 12u, 0u);
    lock_alert_port_set_event_sink(&r->port, on_event, r);
}

static void rig_step(prig_t *r, uint32_t now, int do_feed)
{
    if (do_feed != 0)
    {
        (void)hall_sensor_feed(&r->hall, r->raw, now);
    }
    r->now = now;
    lock_alert_port_tick(&r->port, now, &r->out);

    if (r->out.lo.beep_on != 0u)
    {
        if ((r->has_prev == 0u) || (r->prev.lo.beep_on == 0u)) { r->beep_rises++; }
    }
    else if ((r->has_prev != 0u) && (r->prev.lo.beep_on != 0u))
    {
        r->beep_falls++;
    }
    if (r->out.beep_release != 0u) { r->releases++; }

    rig_print_timeline(r);
    r->prev = r->out;
    r->has_prev = 1u;
}

static void rig_tick(prig_t *r, uint32_t now) { rig_step(r, now, 1); }
static void rig_tick_nofeed(prig_t *r, uint32_t now) { rig_step(r, now, 0); }

static void rig_set_door(prig_t *r, int open) { r->raw = (open != 0) ? 0u : 1u; }

static int rig_fail(prig_t *r, lock_auth_method_t m, uint32_t now)
{
    int fired = lock_auth_attempt(&r->auth, m, 0, now);

    rig_tick(r, now);
    return fired;
}

static int rig_ok(prig_t *r, lock_auth_method_t m, uint32_t now)
{
    int fired = lock_auth_attempt(&r->auth, m, 1, now);

    rig_tick(r, now);
    return fired;
}

/* 便捷：以 rtc_time 日历生成 unix 秒（2026-12-26 hh:mm:00Z），用于夜间边界。 */
static uint32_t unix_at(uint32_t hour, uint32_t minute)
{
    uint32_t out = 0u;

    if (rtc_time_to_unix(2026u, 12u, 26u, hour, minute, 0u, &out) != RTC_TIME_OK)
    {
        return 0u;
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* C1：门久开（真实 hall 门态 + lock_auth 回锁）                        */
/* ------------------------------------------------------------------ */

static void test_c1(void)
{
    prig_t r;

    printf("\n== C1 门久开提醒（真实 hall_sensor 门态）==\n");

    /* C1a：靠近=开门；5 s 自动回锁不清门态；至 30 s 才提醒。 */
    rig_init(&r, "C1a", 0u);
    rig_tick(&r, 0u); /* 关门稳态 */
    CHECK(r.out.door_known == 1u);
    CHECK(r.out.door_open == 0u);

    rig_set_door(&r, 1); /* 靠近 → 开门 */
    rig_tick(&r, 0u);
    CHECK(r.out.door_known == 1u);
    CHECK(r.out.door_open == 1u);        /* 靠近=开门 */
    CHECK(r.out.lo.events == 0u);

    CHECK(lock_auth_attempt(&r.auth, LOCK_AUTH_METHOD_PIN, 1, 0u) == 1); /* 开锁 */
    rig_tick(&r, 0u);

    CHECK(lock_auth_tick(&r.auth, 5000u) == 1); /* 5 s 回锁 */
    rig_tick(&r, 5000u);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(r.out.door_open == 1u);        /* 回锁不改变门态 */
    CHECK(r.out.lo.door_long_active == 0u);
    CHECK(r.out.lo.events == 0u);

    rig_tick(&r, 29999u); /* 29.999 s 不提醒 */
    CHECK(r.out.lo.events == 0u);
    CHECK(r.out.lo.door_long_active == 0u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_NONE);

    rig_tick(&r, 30000u); /* 恰好 30 s：久开 + 提醒 */
    CHECK(r.out.lo.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.lo.long_open_events == 1u);
    CHECK(r.out.lo.reminder_events == 1u);
    CHECK(r.out.lo.door_long_active == 1u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.cnt_record == 1u);
    CHECK(r.cnt_remind == 1u);

    rig_tick(&r, 60000u); /* 60 s：仅重复提醒，久开记录不再增加 */
    CHECK(r.out.lo.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK(r.out.lo.long_open_events == 1u);
    CHECK(r.out.lo.reminder_events == 2u);
    CHECK(r.cnt_record == 1u);
    CHECK(r.cnt_remind == 2u);

    rig_set_door(&r, 0); /* 关门 → 停止提示 */
    rig_tick(&r, 60000u);
    CHECK(r.out.door_open == 0u);
    CHECK(r.out.lo.door_long_active == 0u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.beep_falls >= 1u);
    CHECK(r.port.event_batches == r.port.event_sink_hits); /* 事件回调对账：事件拍均回调 sink */
    CHECK(r.out.lo.long_open_events == r.cnt_record);      /* 久开记录累计==回调计数 */
    CHECK(r.out.lo.reminder_events == r.cnt_remind);       /* 提醒累计==回调计数 */

    /* C1u：未知门态不报警（hall 从未 feed，保持 UNKNOWN）。 */
    rig_init(&r, "C1u", 0u);
    rig_tick_nofeed(&r, 0u);
    CHECK(r.out.door_known == 0u);
    rig_tick_nofeed(&r, 60000u);
    CHECK(r.out.door_known == 0u);
    CHECK(r.out.lo.events == 0u);
    CHECK(r.out.lo.door_long_active == 0u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_NONE);

    /* C1w：uint32 毫秒回绕仍能按 30 s 触发。 */
    {
        uint32_t start = 0xFFFFFFFFu - 1000u; /* 距回绕约 1 s */
        uint32_t t30 = (uint32_t)(start + 30000u);

        rig_init(&r, "C1w", start);
        rig_tick(&r, start);
        rig_set_door(&r, 1);
        rig_tick(&r, start);
        rig_tick(&r, t30);
        CHECK(r.out.lo.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
        CHECK(r.out.lo.long_open_events == 1u);
        CHECK(r.out.lo.reminder_events == 1u);
    }
}

/* ------------------------------------------------------------------ */
/* C2：混合五错 → 锁定只报一次                                          */
/* ------------------------------------------------------------------ */

static void test_c2(void)
{
    prig_t r;
    uint32_t base = 10000u;

    printf("\n== C2 混合五错与 60 s 锁定（真实 lock_auth）==\n");

    rig_init(&r, "C2", base);
    rig_tick(&r, base); /* 关门稳态 */

    /* 前 4 次：PIN / 卡 / 指纹 / PIN，均不锁定、无锁定报警。 */
    CHECK(rig_fail(&r, LOCK_AUTH_METHOD_PIN, base + 0u) == 0);
    CHECK(r.cnt_lockout == 0u);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_DENIED);
    CHECK(rig_fail(&r, LOCK_AUTH_METHOD_CARD, base + 100u) == 0);
    CHECK(r.cnt_lockout == 0u);
    CHECK(rig_fail(&r, LOCK_AUTH_METHOD_FINGER, base + 200u) == 0);
    CHECK(r.cnt_lockout == 0u);
    CHECK(rig_fail(&r, LOCK_AUTH_METHOD_PIN, base + 300u) == 0);
    CHECK(r.cnt_lockout == 0u);
    CHECK(lock_auth_fail_count(&r.auth) == 4u);

    /* 第 5 次：卡 → 进入 LOCKOUT，仅报一次锁定报警。 */
    CHECK(rig_fail(&r, LOCK_AUTH_METHOD_CARD, base + 400u) == 0);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_LOCKOUT);
    CHECK(r.out.lo.events == (uint16_t)LOCK_ALERT_EV_LOCKOUT_ALARM);
    CHECK(r.out.lo.lockout_events == 1u);
    CHECK(r.out.lo.lockout_active == 1u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.cnt_lockout == 1u);

    /* 锁定持续期间多拍不重复报警。 */
    rig_tick(&r, base + 500u);
    rig_tick(&r, base + 600u);
    rig_tick(&r, base + 1000u);
    CHECK(r.cnt_lockout == 1u);
    CHECK(r.out.lo.events == 0u);

    /* 59.999 s 正确码仍拒绝；60 s 到期恢复。锁定在 base+400 进入，deadline=base+60400。 */
    CHECK(rig_ok(&r, LOCK_AUTH_METHOD_PIN, base + 400u + 59999u) == 0);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_LOCKOUT);
    CHECK(r.cnt_lockout == 1u);

    CHECK(lock_auth_tick(&r.auth, base + 400u + 60000u) == 1); /* 到期回 IDLE */
    rig_tick(&r, base + 400u + 60000u);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(r.out.lo.lockout_active == 0u);
    CHECK(r.out.lo.rgb != LOCK_ALERT_RGB_RED);
    CHECK(rig_ok(&r, LOCK_AUTH_METHOD_PIN, base + 400u + 60000u) == 1); /* 恢复可用 */
    CHECK(r.cnt_lockout == 1u);
    CHECK(r.out.lo.lockout_events == r.cnt_lockout);       /* 告警回调对账：累计==回调计数 */
    CHECK(r.port.event_batches == r.port.event_sink_hits);
}

/* ------------------------------------------------------------------ */
/* C3：夜间勿扰（真实 rtc_time 可信时间）                               */
/* ------------------------------------------------------------------ */

static void rig_night(prig_t *r, const char *tag, uint8_t known, uint32_t unix_sec,
                      uint8_t hour, uint8_t minute)
{
    rig_init(r, tag, 0u);
    if (known != 0u)
    {
        lock_alert_port_set_unix(&r->port, unix_sec);
    }
    else
    {
        lock_alert_port_set_time_of_day(&r->port, 0u, hour, minute);
    }
}

static void night_open_to_30(prig_t *r)
{
    rig_tick(r, 0u);       /* 关门稳态 */
    rig_set_door(r, 1);    /* 开门 */
    rig_tick(r, 0u);
    rig_tick(r, 30000u);   /* 稳定开门 30 s */
}

static void test_c3(void)
{
    prig_t r;

    printf("\n== C3 夜间勿扰（AUTO 边界，真实 rtc_time）==\n");

    /* 21:59 不静音：久开有蜂鸣。 */
    rig_night(&r, "C3-2159", 1u, unix_at(21u, 59u), 0u, 0u);
    night_open_to_30(&r);
    CHECK(r.out.lo.dnd_silenced == 0u);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.cnt_remind == 1u);

    /* 22:00 静音：久开保留黄闪与事件，但无蜂鸣。 */
    rig_night(&r, "C3-2200", 1u, unix_at(22u, 0u), 0u, 0u);
    night_open_to_30(&r);
    CHECK(r.out.lo.dnd_silenced == 1u);
    CHECK(r.out.lo.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.lo.door_long_active == 1u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);   /* 夜间保留提示 */
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_NONE);   /* 但无蜂鸣 */
    CHECK(r.cnt_remind == 1u);

    /* 06:59 静音；07:00 不静音。 */
    rig_night(&r, "C3-0659", 1u, unix_at(6u, 59u), 0u, 0u);
    night_open_to_30(&r);
    CHECK(r.out.lo.dnd_silenced == 1u);

    rig_night(&r, "C3-0700", 1u, unix_at(7u, 0u), 0u, 0u);
    night_open_to_30(&r);
    CHECK(r.out.lo.dnd_silenced == 0u);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);

    /* 时间未知按日间：不静音。 */
    rig_night(&r, "C3-unk", 0u, 0u, 0u, 0u);
    night_open_to_30(&r);
    CHECK(r.out.lo.dnd_silenced == 0u);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);

    /* 夜间锁定仍红灯+三鸣，不受静音影响。 */
    rig_night(&r, "C3-lock", 1u, unix_at(23u, 0u), 0u, 0u);
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 1u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_PIN, 100u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_CARD, 200u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_FINGER, 300u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_PIN, 400u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_CARD, 500u);
    CHECK(r.out.lo.lockout_active == 1u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_LOCKOUT); /* 静音中锁定仍响 */
    CHECK(r.cnt_lockout == 1u);
}

/* ------------------------------------------------------------------ */
/* C4：久开与第 5 次错误同拍                                             */
/* ------------------------------------------------------------------ */

static void test_c4(void)
{
    prig_t r;

    printf("\n== C4 久开与第 5 次错误同拍 ==\n");

    rig_init(&r, "C4", 0u);
    rig_tick(&r, 0u);
    rig_set_door(&r, 1); /* 开门 */
    rig_tick(&r, 0u);

    /* 前 4 次错误在 30 s 之前，避免提前锁定。 */
    (void)rig_fail(&r, LOCK_AUTH_METHOD_PIN, 100u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_CARD, 200u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_FINGER, 300u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_PIN, 400u);
    CHECK(r.cnt_lockout == 0u);

    /* 第 5 次错误恰在稳定开门 30 s（同拍）：仅输出锁定节奏，久开事件仍记录。 */
    CHECK(lock_auth_attempt(&r.auth, LOCK_AUTH_METHOD_CARD, 0, 30000u) == 0);
    rig_tick(&r, 30000u);
    CHECK((r.out.lo.events & (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECORD) != 0u);
    CHECK((r.out.lo.events & (uint16_t)LOCK_ALERT_EV_DOOR_REMIND) != 0u);
    CHECK((r.out.lo.events & (uint16_t)LOCK_ALERT_EV_LOCKOUT_ALARM) != 0u);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_LOCKOUT); /* 只响锁定节奏 */
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.lo.door_long_active == 1u);                /* 久开计时继续 */
    CHECK(r.out.lo.lockout_active == 1u);
    CHECK(r.cnt_record == 1u);
    CHECK(r.cnt_remind == 1u);
    CHECK(r.cnt_lockout == 1u);

    /* 60 s：久开提醒到点但被锁定占用，事件仍计数；仍红灯+锁定节奏。 */
    rig_tick(&r, 60000u);
    CHECK(r.out.lo.reminder_events == 2u); /* 到点照记 */
    CHECK(r.cnt_remind == 2u);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_NONE); /* 锁定三鸣已结束，不重复起鸣 */
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.lo.lockout_active == 1u);

    /* 关门不解除锁定：门态清除，锁定保持。 */
    rig_set_door(&r, 0);
    rig_tick(&r, 60050u);
    CHECK(r.out.lo.door_long_active == 0u);
    CHECK(r.out.lo.lockout_active == 1u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_RED);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_LOCKOUT);

    /* 锁定到期（30000+60000=90000）后恢复。 */
    CHECK(lock_auth_tick(&r.auth, 90000u) == 1);
    rig_tick(&r, 90000u);
    CHECK(r.out.lo.lockout_active == 0u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_NONE);
}

/* ------------------------------------------------------------------ */
/* C3tz：Unix 入口显式时区（复验整改：UTC 拆分 vs 本地勿扰）           */
/* ------------------------------------------------------------------ */

static void test_c3tz(void)
{
    prig_t r;
    uint32_t u = 0u;
    const int32_t tz = 480; /* UTC+8 */

    printf("\n== C3tz Unix 入口时区换算（UTC+8 本地勿扰，复验整改）==\n");

    /* 14:00 UTC = 本地 22:00 -> 静音；13:59 UTC = 本地 21:59 -> 不静音。 */
    rig_init(&r, "C3tz-2200", 0u);
    u = 0u; (void)rtc_time_to_unix(2026u, 12u, 26u, 14u, 0u, 0u, &u);
    lock_alert_port_set_unix_tz(&r.port, u, tz);
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 1u);   /* 本地 22:00 */

    rig_init(&r, "C3tz-2159", 0u);
    u = 0u; (void)rtc_time_to_unix(2026u, 12u, 26u, 13u, 59u, 0u, &u);
    lock_alert_port_set_unix_tz(&r.port, u, tz);
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 0u);   /* 本地 21:59 */

    /* 本地 06:59 (UTC 前一日 22:59) -> 静音；本地 07:00 (UTC 前一日 23:00) -> 不静音。 */
    rig_init(&r, "C3tz-0659", 0u);
    u = 0u; (void)rtc_time_to_unix(2026u, 12u, 25u, 22u, 59u, 0u, &u);
    lock_alert_port_set_unix_tz(&r.port, u, tz);
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 1u);   /* 本地 06:59 */

    rig_init(&r, "C3tz-0700", 0u);
    u = 0u; (void)rtc_time_to_unix(2026u, 12u, 25u, 23u, 0u, 0u, &u);
    lock_alert_port_set_unix_tz(&r.port, u, tz);
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 0u);   /* 本地 07:00 */

    /* 跨日：UTC 12/25 16:00 + 8h = 本地 12/26 00:00 -> 静音。 */
    rig_init(&r, "C3tz-cross", 0u);
    u = 0u; (void)rtc_time_to_unix(2026u, 12u, 25u, 16u, 0u, 0u, &u);
    lock_alert_port_set_unix_tz(&r.port, u, tz);
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 1u);   /* 跨日到 12/26 00:00 */

    /* 失信：unix=0 -> 时间未知 -> 日间不静音。 */
    rig_init(&r, "C3tz-unknown", 0u);
    lock_alert_port_set_unix_tz(&r.port, 0u, tz);
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 0u);

    /* 兼容入口 set_unix 按 UTC：14:00 UTC 判 14:00 不静音（非 UTC 部署须用 tz 入口）。 */
    rig_init(&r, "C3tz-utc", 0u);
    u = 0u; (void)rtc_time_to_unix(2026u, 12u, 26u, 14u, 0u, 0u, &u);
    lock_alert_port_set_unix(&r.port, u); /* offset=0 */
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 0u);

    /* 夜间锁定仍报警：本地 23:00 (UTC 15:00) 静音，混合五错 -> 红灯 + 锁定三鸣。 */
    rig_init(&r, "C3tz-lock", 0u);
    u = 0u; (void)rtc_time_to_unix(2026u, 12u, 26u, 15u, 0u, 0u, &u); /* +8h = 23:00 */
    lock_alert_port_set_unix_tz(&r.port, u, tz);
    rig_tick(&r, 0u);
    CHECK(r.out.lo.dnd_silenced == 1u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_PIN, 100u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_CARD, 200u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_FINGER, 300u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_PIN, 400u);
    (void)rig_fail(&r, LOCK_AUTH_METHOD_CARD, 500u);
    CHECK(r.out.lo.lockout_active == 1u);
    CHECK(r.out.lo.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.lo.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.cnt_lockout == 1u);
    CHECK(r.out.lo.lockout_events == r.cnt_lockout);   /* 告警回调对账：累计==回调次数 */
    CHECK(r.port.event_batches == r.port.event_sink_hits);
}

int main(void)
{
    test_c1();
    test_c2();
    test_c3();
    test_c3tz();
    test_c4();

    printf("\n[lock_alert_port] %d/%d checks passed, %d failure(s)\n",
           g_checks - g_failures, g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
