/*
 * test_lock_alert.c — 门久开提醒/异常锁定报警/蜂鸣节奏/夜间勿扰主机测试（gcc，无 HAL/RTOS）。
 *
 * 覆盖 docs/27 §5 C1~C4：
 *   C1 开门 5 / 29.999 / 30 / 60 s 与关门清除；5 s 自动回锁不影响门态；多回合各记一条久开事件。
 *   C2 错 PIN/卡/指纹/PIN/卡 5 次；第 5 次进入 60 s 锁定；三次 300/200 ms 蜂鸣；锁定中不重复；
 *      59.999 s 拒正确码、60 s 恢复；长时间保持 LOCKOUT（模拟 v0.3.7 指纹长按只给一次结果）不重复报警。
 *   C3 勿扰 AUTO 边界 21:59/22:00/06:59/07:00 与时间未知；普通反馈静音；门久开静音仍有黄闪；
 *      锁定报警在勿扰中仍响。
 *   C4 久开 30 s 与第 5 次错误同拍：只响异常节奏，久开周期不重置；锁定中门提醒被抑制但次数照记；
 *      关门不解除锁定；锁定到期后久开提醒按原周期恢复。
 * 另含 uint32 毫秒回绕（C1w/C2w）与可调阈值检查（C1cfg/C1lim/C1limmin/C1limrej：
 * 0 保留默认、1 与 0x7FFFFFFF 边界生效、>=2^31 整次拒绝且不改写原配置、不首拍误触发）。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "lock_alert.h"
#include "lock_auth.h"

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
    lock_alert_t alert;
    lock_auth_t auth;
    uint32_t now;
    uint8_t door_known;
    uint8_t door_open;
    uint8_t time_known;
    uint8_t hour;
    uint8_t minute;
    lock_alert_out_t out;
    lock_alert_out_t prev;
    uint8_t has_prev;
    uint32_t beep_rises;
    uint32_t beep_falls;
} rig_t;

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

static const char *door_name(const rig_t *r)
{
    if (r->door_known == 0u) { return "unknown"; }
    return (r->door_open != 0u) ? "open" : "closed";
}

static void rig_print_timeline(const rig_t *r)
{
    const lock_alert_out_t *o = &r->out;
    const lock_alert_out_t *p = &r->prev;
    int changed;
    int first;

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
                  (o->lockout_events != p->lockout_events);
    }
    if (!changed)
    {
        return;
    }

    printf("[%s] t=%lu door=%s dnd=%u rgb=%-12s beep=%s owner=%-9s long=%u lock=%u ev=",
           r->tag, (unsigned long)r->now, door_name(r), (unsigned)o->dnd_silenced,
           rgb_name(o->rgb), (o->beep_on != 0u) ? "ON" : "off",
           owner_name(o->beep_owner), (unsigned)o->door_long_active,
           (unsigned)o->lockout_active);
    if (o->events == 0u)
    {
        printf("-");
    }
    else
    {
        first = 1;
        if ((o->events & LOCK_ALERT_EV_DOOR_LONG_RECORD) != 0u)
        {
            printf("DOOR_LONG_RECORD");
            first = 0;
        }
        if ((o->events & LOCK_ALERT_EV_DOOR_REMIND) != 0u)
        {
            printf("%sREMIND#%lu", (first != 0) ? "" : "|",
                   (unsigned long)o->reminder_events);
            first = 0;
        }
        if ((o->events & LOCK_ALERT_EV_LOCKOUT_ALARM) != 0u)
        {
            printf("%sLOCKOUT_ALARM#%lu", (first != 0) ? "" : "|",
                   (unsigned long)o->lockout_events);
            first = 0;
        }
    }
    printf(" rem=%lu longEv=%lu lockEv=%lu\n",
           (unsigned long)o->reminder_events, (unsigned long)o->long_open_events,
           (unsigned long)o->lockout_events);
}

static void rig_init(rig_t *r, const char *tag, uint32_t start_now)
{
    memset(r, 0, sizeof(*r));
    r->tag = tag;
    r->now = start_now;
    r->door_known = 1u;
    r->door_open = 0u;
    r->time_known = 1u;
    r->hour = 12u;
    r->minute = 0u;
    lock_alert_init(&r->alert, start_now);
    lock_auth_init(&r->auth, start_now);
}

static void rig_set_time(rig_t *r, uint8_t known, uint8_t hour, uint8_t minute)
{
    r->time_known = known;
    r->hour = hour;
    r->minute = minute;
}

static void rig_tick_at(rig_t *r, uint32_t now)
{
    lock_alert_in_t in;

    memset(&in, 0, sizeof(in));
    in.now_ms = now;
    in.door_known = r->door_known;
    in.door_open = r->door_open;
    in.auth_state = lock_auth_state(&r->auth);
    in.time_known = r->time_known;
    in.hour = r->hour;
    in.minute = r->minute;

    r->now = now;
    lock_alert_tick(&r->alert, &in, &r->out);
    if (r->out.beep_on != 0u)
    {
        if ((r->has_prev == 0u) || (r->prev.beep_on == 0u))
        {
            r->beep_rises++;
        }
    }
    else if ((r->has_prev != 0u) && (r->prev.beep_on != 0u))
    {
        r->beep_falls++;
    }
    rig_print_timeline(r);
    r->prev = r->out;
    r->has_prev = 1u;
}

static int rig_auth_fail(rig_t *r, lock_auth_method_t method, uint32_t now)
{
    int fired = lock_auth_attempt(&r->auth, method, 0, now);

    rig_tick_at(r, now);
    return fired;
}

static int rig_auth_ok(rig_t *r, lock_auth_method_t method, uint32_t now)
{
    int fired = lock_auth_attempt(&r->auth, method, 1, now);

    rig_tick_at(r, now);
    return fired;
}

static int rig_auth_tick(rig_t *r, uint32_t now)
{
    int changed = lock_auth_tick(&r->auth, now);

    rig_tick_at(r, now);
    return changed;
}

/* ------------------------------------------------------------------ */
/* C1：久开阈值/周期/关门清除/自动回锁独立                              */
/* ------------------------------------------------------------------ */

static void test_c1(void)
{
    rig_t r;
    uint32_t wrap_at;
    uint32_t start;
    uint32_t t30;

    printf("\n== C1 门久开提醒 ==\n");

    /* C1a：开门 5 s 后关门，无提醒；期间 5 s 自动回锁发生但门态计时独立。 */
    rig_init(&r, "C1a", 0u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    CHECK(lock_auth_attempt(&r.auth, LOCK_AUTH_METHOD_PIN, 1, 0u) == 1);
    rig_tick_at(&r, 0u);
    CHECK(rig_auth_tick(&r, 5000u) == 1);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.long_open_events == 0u);
    CHECK(r.out.reminder_events == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    r.door_open = 0u;
    rig_tick_at(&r, 5000u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.beep_rises == 0u);

    /* C1b：开门 29.999 s 即关门：不提醒。 */
    rig_init(&r, "C1b", 10000u);
    r.door_open = 1u;
    rig_tick_at(&r, 10000u);
    rig_tick_at(&r, 39999u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.long_open_events == 0u);
    r.door_open = 0u;
    rig_tick_at(&r, 39999u);
    CHECK(r.out.events == 0u);

    /* C1c：开门 30 s 提醒一次后关门：两短鸣 150/150/150 ms，关门即停。 */
    rig_init(&r, "C1c", 50000u);
    r.door_open = 1u;
    rig_tick_at(&r, 50000u);
    rig_tick_at(&r, 79999u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);

    rig_tick_at(&r, 80000u); /* 稳定开门恰好 30 s */
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.long_open_events == 1u);
    CHECK(r.out.reminder_events == 1u);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 1u);

    rig_tick_at(&r, 80149u); /* 150 ms 内仍响 */
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, 80150u); /* 间隔 150 ms */
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, 80299u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, 80300u); /* 第二声开始 */
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 2u);
    rig_tick_at(&r, 80449u);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, 80450u); /* 第二声结束，节奏归还 */
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.beep_rises == 2u);
    CHECK(r.beep_falls == 2u);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);

    r.door_open = 0u;
    rig_tick_at(&r, 80460u); /* 关门清除：本次久开已记录，产生一次恢复边沿 */
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECOVER);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.reminder_events == 1u);
    CHECK(r.out.long_open_events == 1u);
    rig_tick_at(&r, 110000u); /* 关门后不再提醒 */
    CHECK(r.out.events == 0u);
    CHECK(r.out.reminder_events == 1u);

    /* C1d：持续开门 60 s，每 30 s 提醒，同一次开门只记一条久开事件；5 s 回锁不影响。 */
    rig_init(&r, "C1d", 0u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    CHECK(rig_auth_ok(&r, LOCK_AUTH_METHOD_FINGER, 0u) == 1);
    CHECK(rig_auth_tick(&r, 5000u) == 1);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);

    rig_tick_at(&r, 29999u);
    CHECK(r.out.events == 0u);
    rig_tick_at(&r, 30000u);
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.long_open_events == 1u);
    CHECK(r.out.reminder_events == 1u);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 1u);

    rig_tick_at(&r, 30150u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, 30300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 2u);
    rig_tick_at(&r, 30450u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);
    CHECK(r.beep_rises == 2u);

    rig_tick_at(&r, 59999u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.reminder_events == 1u);

    rig_tick_at(&r, 60000u);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK((r.out.events & LOCK_ALERT_EV_DOOR_LONG_RECORD) == 0u);
    CHECK(r.out.long_open_events == 1u);
    CHECK(r.out.reminder_events == 2u);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 3u);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);

    r.door_open = 0u;
    rig_tick_at(&r, 60050u); /* 第二声提醒中途关门：立即停止，并产生一次恢复边沿 */
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECOVER);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.out.reminder_events == 2u);
    CHECK(r.out.long_open_events == 1u);
    rig_tick_at(&r, 90000u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.reminder_events == 2u);

    /* 下一次开门重新记一条久开事件（每次开门一条）。 */
    rig_init(&r, "C1e", 0u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    rig_tick_at(&r, 30000u);
    CHECK(r.out.long_open_events == 1u);
    r.door_open = 0u;
    rig_tick_at(&r, 30010u);
    r.door_open = 1u;
    rig_tick_at(&r, 40000u);
    rig_tick_at(&r, 70000u);
    CHECK(r.out.long_open_events == 2u);
    CHECK(r.out.reminder_events == 2u);

    /* 未知门态不报警。 */
    rig_init(&r, "C1u", 0u);
    r.door_known = 0u;
    rig_tick_at(&r, 0u);
    rig_tick_at(&r, 60000u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);

    /* C1w：uint32 毫秒回绕（提醒时刻与蜂鸣节奏均跨 0xFFFFFFFF -> 0）。 */
    wrap_at = 0xFFFFFF00u;
    start = wrap_at - LOCK_ALERT_OPEN_DELAY_MS;
    rig_init(&r, "C1w", start);
    r.door_open = 1u;
    rig_tick_at(&r, start);
    rig_tick_at(&r, wrap_at - 1u);
    CHECK(r.out.events == 0u);
    t30 = wrap_at;
    CHECK((t30 + LOCK_ALERT_REMIND_ON_MS + LOCK_ALERT_REMIND_OFF_MS) < t30); /* 蜂鸣节奏跨回绕 */
    rig_tick_at(&r, t30);
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, t30 + 150u); /* 0xFFFFFF96 -> 回绕后 0x00000096 */
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, t30 + 300u);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, t30 + 450u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, t30 + LOCK_ALERT_OPEN_REPEAT_MS - 1u);
    CHECK(r.out.events == 0u);
    rig_tick_at(&r, t30 + LOCK_ALERT_OPEN_REPEAT_MS);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK(r.out.reminder_events == 2u);
    CHECK(r.out.long_open_events == 1u);
    r.door_open = 0u;
    rig_tick_at(&r, t30 + LOCK_ALERT_OPEN_REPEAT_MS + 50u);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);

    /* 可调阈值（默认 30 s 以外的配置）：1 s 阈值 / 2 s 周期。 */
    rig_init(&r, "C1cfg", 0u);
    lock_alert_set_long_open(&r.alert, 1000u, 2000u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    rig_tick_at(&r, 999u);
    CHECK(r.out.events == 0u);
    rig_tick_at(&r, 1000u);
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    rig_tick_at(&r, 3000u); /* 周期 2 s，下一次在 t=3000 */
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK(r.out.reminder_events == 2u);

    /* C1lim：lock_alert_set_long_open 范围检查与边界值。 */
    rig_init(&r, "C1lim", 0u);
    CHECK(r.alert.open_delay_ms == LOCK_ALERT_OPEN_DELAY_MS);
    CHECK(r.alert.open_repeat_ms == LOCK_ALERT_OPEN_REPEAT_MS);

    /* 0 仍表示该项使用默认 30000 ms（可单项生效）。 */
    lock_alert_set_long_open(&r.alert, 0u, 0u);
    CHECK(r.alert.open_delay_ms == LOCK_ALERT_OPEN_DELAY_MS);
    CHECK(r.alert.open_repeat_ms == LOCK_ALERT_OPEN_REPEAT_MS);
    lock_alert_set_long_open(&r.alert, 0u, 2000u);
    CHECK(r.alert.open_delay_ms == LOCK_ALERT_OPEN_DELAY_MS);
    CHECK(r.alert.open_repeat_ms == 2000u);
    lock_alert_set_long_open(&r.alert, 1000u, 0u);
    CHECK(r.alert.open_delay_ms == 1000u);
    CHECK(r.alert.open_repeat_ms == LOCK_ALERT_OPEN_REPEAT_MS);

    /* 最小非零边界 1 ms 接受。 */
    rig_init(&r, "C1limmin", 0u);
    lock_alert_set_long_open(&r.alert, 1u, 1u);
    CHECK(r.alert.open_delay_ms == 1u);
    CHECK(r.alert.open_repeat_ms == 1u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    CHECK(r.out.events == 0u);
    rig_tick_at(&r, 1u);
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);

    /* 上限 0x7FFFFFFF 接受：恰在 +0x7FFFFFFF 触发，不提前；周期同为上限。 */
    rig_init(&r, "C1lim", 0u);
    lock_alert_set_long_open(&r.alert, LOCK_ALERT_LONG_OPEN_MAX_MS,
                             LOCK_ALERT_LONG_OPEN_MAX_MS);
    CHECK(r.alert.open_delay_ms == LOCK_ALERT_LONG_OPEN_MAX_MS);
    CHECK(r.alert.open_repeat_ms == LOCK_ALERT_LONG_OPEN_MAX_MS);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);
    rig_tick_at(&r, LOCK_ALERT_LONG_OPEN_MAX_MS - 1u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);
    rig_tick_at(&r, LOCK_ALERT_LONG_OPEN_MAX_MS);
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, LOCK_ALERT_LONG_OPEN_MAX_MS * 2u); /* 下一提醒 = 0xFFFFFFFE */
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK(r.out.reminder_events == 2u);
    CHECK(r.out.long_open_events == 1u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);

    /* 超范围（>=2^31）：整次调用忽略，先前有效配置与默认配置均不被改写。 */
    rig_init(&r, "C1limrej", 0u);
    lock_alert_set_long_open(&r.alert, 0x80000000u, 0x80000000u);
    CHECK(r.alert.open_delay_ms == LOCK_ALERT_OPEN_DELAY_MS);
    CHECK(r.alert.open_repeat_ms == LOCK_ALERT_OPEN_REPEAT_MS);
    lock_alert_set_long_open(&r.alert, 1000u, 2000u);
    lock_alert_set_long_open(&r.alert, 0x80000000u, 0u);
    CHECK(r.alert.open_delay_ms == 1000u);
    CHECK(r.alert.open_repeat_ms == 2000u);
    lock_alert_set_long_open(&r.alert, 500u, 0x80000000u);
    CHECK(r.alert.open_delay_ms == 1000u);
    CHECK(r.alert.open_repeat_ms == 2000u);
    lock_alert_set_long_open(&r.alert, 0x80000001u, 0x80000001u);
    CHECK(r.alert.open_delay_ms == 1000u);
    CHECK(r.alert.open_repeat_ms == 2000u);
    lock_alert_set_long_open(&r.alert, 0xFFFFFFFFu, 1000u);
    CHECK(r.alert.open_delay_ms == 1000u);
    CHECK(r.alert.open_repeat_ms == 2000u);
    lock_alert_set_long_open(&r.alert, 1000u, 0xFFFFFFFFu);
    CHECK(r.alert.open_delay_ms == 1000u);
    CHECK(r.alert.open_repeat_ms == 2000u);

    /* 验收诊断用例 0x80000001：拒绝后开门首拍不再误触发，仍按保留的 1 s 配置提醒。 */
    lock_alert_set_long_open(&r.alert, 0x80000001u, 0u);
    CHECK(r.alert.open_delay_ms == 1000u);
    CHECK(r.alert.open_repeat_ms == 2000u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.long_open_events == 0u);
    rig_tick_at(&r, 999u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.door_long_active == 0u);
    rig_tick_at(&r, 1000u);
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.reminder_events == 1u);
    CHECK(r.out.long_open_events == 1u);
}

/* ------------------------------------------------------------------ */
/* C2：混合五次失败锁定、报警节奏、不重复触发与 60 s 边界               */
/* ------------------------------------------------------------------ */

static void test_c2(void)
{
    rig_t r;
    uint32_t t0;
    uint32_t lock_at;
    uint32_t wrap_at;
    uint32_t start;
    int i;

    printf("\n== C2 异常锁定报警 ==\n");

    rig_init(&r, "C2", 0u);

    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_PIN, 1000u) == 0);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_DENIED);
    CHECK(lock_auth_fail_count(&r.auth) == 1u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.lockout_active == 0u);
    CHECK(r.out.lockout_events == 0u);
    CHECK(rig_auth_tick(&r, 3000u) == 1);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(lock_auth_fail_count(&r.auth) == 1u);

    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_CARD, 4000u) == 0);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_DENIED);
    CHECK(rig_auth_tick(&r, 6000u) == 1);
    CHECK(lock_auth_fail_count(&r.auth) == 2u);

    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_FINGER, 7000u) == 0);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_DENIED);
    CHECK(rig_auth_tick(&r, 9000u) == 1);
    CHECK(lock_auth_fail_count(&r.auth) == 3u);

    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_PIN, 10000u) == 0);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_DENIED);
    CHECK(rig_auth_tick(&r, 12000u) == 1);
    CHECK(lock_auth_fail_count(&r.auth) == 4u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.beep_rises == 0u);
    CHECK(r.out.lockout_events == 0u);

    /* 第 5 次失败（卡）→ LOCKOUT：红灯 + 三次 300/200 ms 蜂鸣。 */
    t0 = 13000u;
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_CARD, t0) == 0);
    CHECK(lock_auth_is_locked_out(&r.auth) == 1);
    CHECK(lock_auth_fail_count(&r.auth) == 5u);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_LOCKOUT_ALARM);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 1u);

    rig_tick_at(&r, t0 + 299u);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, t0 + 300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, t0 + 499u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, t0 + 500u);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 2u);
    rig_tick_at(&r, t0 + 799u);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, t0 + 800u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, t0 + 999u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, t0 + 1000u);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 3u);
    rig_tick_at(&r, t0 + 1299u);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, t0 + 1300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.beep_rises == 3u);
    CHECK(r.beep_falls == 3u);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.events == 0u);

    /* 锁定持续期间保持 LOCKOUT（v0.3.7 指纹长按一次只产生一次认证结果）：不重复起鸣。 */
    for (i = 0; i < 200; i++)
    {
        rig_tick_at(&r, t0 + 1400u + (uint32_t)i * 10u);
        CHECK(r.out.events == 0u);
        CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
        CHECK(r.out.beep_on == 0u);
        CHECK(r.out.lockout_active == 1u);
        CHECK(r.out.lockout_events == 1u);
        CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    }
    CHECK(r.beep_rises == 3u);

    /* 59.999 s 仍锁定：正确码拒绝，不重复报警。 */
    CHECK(lock_auth_attempt(&r.auth, LOCK_AUTH_METHOD_PIN, 1, t0 + LOCK_AUTH_LOCKOUT_MS - 1u) == 0);
    rig_tick_at(&r, t0 + LOCK_AUTH_LOCKOUT_MS - 1u);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_LOCKOUT);
    CHECK(r.out.events == 0u);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.beep_rises == 3u);

    /* 60 s 到期恢复：正确码可开锁，锁定报警不重触发。 */
    CHECK(lock_auth_attempt(&r.auth, LOCK_AUTH_METHOD_PIN, 1, t0 + LOCK_AUTH_LOCKOUT_MS) == 1);
    rig_tick_at(&r, t0 + LOCK_AUTH_LOCKOUT_MS);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_UNLOCKED);
    CHECK(r.out.events == 0u);
    CHECK(r.out.lockout_active == 0u);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.beep_rises == 3u);

    /* C2w：锁定报警节奏与 60 s 期限跨 uint32 回绕。 */
    wrap_at = 0xFFFFFF00u;
    start = wrap_at - 1000u;
    rig_init(&r, "C2w", start);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_PIN, start + 0u) == 0);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_CARD, start + 100u) == 0);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_FINGER, start + 200u) == 0);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_PIN, start + 300u) == 0);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_CARD, start + 400u) == 0);
    lock_at = start + 400u;
    CHECK(lock_at < wrap_at);
    CHECK(lock_auth_is_locked_out(&r.auth) == 1);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_LOCKOUT_ALARM);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, lock_at + 299u);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, lock_at + 300u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, lock_at + 500u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, lock_at + 800u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, lock_at + 1000u); /* 跨 0xFFFFFFFF -> 0 后第三声 */
    CHECK((lock_at + 1000u) < lock_at); /* 已回绕 */
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, lock_at + 1300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.beep_rises == 3u);
    CHECK(r.out.lockout_events == 1u);

    CHECK(lock_auth_attempt(&r.auth, LOCK_AUTH_METHOD_PIN, 1, lock_at + LOCK_AUTH_LOCKOUT_MS - 1u) == 0);
    rig_tick_at(&r, lock_at + LOCK_AUTH_LOCKOUT_MS - 1u);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_LOCKOUT);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.lockout_events == 1u);
    CHECK(lock_auth_attempt(&r.auth, LOCK_AUTH_METHOD_PIN, 1, lock_at + LOCK_AUTH_LOCKOUT_MS) == 1);
    rig_tick_at(&r, lock_at + LOCK_AUTH_LOCKOUT_MS);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_UNLOCKED);
    CHECK(r.out.lockout_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.events == 0u);
    CHECK(r.out.lockout_events == 1u);
}

/* ------------------------------------------------------------------ */
/* C3：勿扰模式（关/开/自动、边界、时间未知、静音保留项）                */
/* ------------------------------------------------------------------ */

static void test_c3(void)
{
    rig_t r;
    uint32_t t0;

    printf("\n== C3 夜间勿扰 ==\n");

    /* 纯函数边界：AUTO [22:00, 07:00)。 */
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 21u, 59u) == 0);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 22u, 0u) == 1);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 22u, 59u) == 1);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 23u, 59u) == 1);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 0u, 0u) == 1);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 6u, 59u) == 1);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 7u, 0u) == 0);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 12u, 0u) == 0);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 0u, 23u, 0u) == 0); /* 时间未知按日间 */
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 24u, 0u) == 0); /* 非法时间按日间 */
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_AUTO, 1u, 12u, 60u) == 0);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_OFF, 1u, 23u, 0u) == 0);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_ON, 1u, 12u, 0u) == 1);
    CHECK(lock_alert_dnd_silenced(LOCK_ALERT_DND_ON, 0u, 12u, 0u) == 1);

    /* 普通反馈放行：默认 AUTO；日间允许，夜间/静音禁止，时间未知恢复日间。 */
    rig_init(&r, "C3-gate", 0u);
    CHECK(lock_alert_get_dnd(&r.alert) == LOCK_ALERT_DND_AUTO);
    rig_tick_at(&r, 0u);
    CHECK(r.out.dnd_silenced == 0u);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_KEY) == 1);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_SUCCESS) == 1);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_VOICE) == 1);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_PROMPT) == 1);

    rig_set_time(&r, 1u, 22u, 0u);
    rig_tick_at(&r, 10u);
    CHECK(r.out.dnd_silenced == 1u);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_KEY) == 0);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_SUCCESS) == 0);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_VOICE) == 0);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_PROMPT) == 0);

    rig_set_time(&r, 0u, 23u, 0u); /* 时间未知 */
    rig_tick_at(&r, 20u);
    CHECK(r.out.dnd_silenced == 0u);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_KEY) == 1);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_VOICE) == 1);

    rig_set_time(&r, 1u, 6u, 59u);
    rig_tick_at(&r, 30u);
    CHECK(r.out.dnd_silenced == 1u);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_KEY) == 0);

    rig_set_time(&r, 1u, 7u, 0u);
    rig_tick_at(&r, 40u);
    CHECK(r.out.dnd_silenced == 0u);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_KEY) == 1);

    lock_alert_set_dnd(&r.alert, LOCK_ALERT_DND_OFF);
    rig_set_time(&r, 1u, 23u, 0u);
    rig_tick_at(&r, 50u);
    CHECK(r.out.dnd_silenced == 0u);
    lock_alert_set_dnd(&r.alert, LOCK_ALERT_DND_ON);
    rig_set_time(&r, 1u, 12u, 0u);
    rig_tick_at(&r, 60u);
    CHECK(r.out.dnd_silenced == 1u);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_VOICE) == 0);

    /* 夜间门外久开：黄闪保留、提醒到点照记，但无声；关门清除。 */
    rig_init(&r, "C3-door", 0u);
    rig_set_time(&r, 1u, 23u, 0u);
    rig_tick_at(&r, 0u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    rig_tick_at(&r, 29999u);
    CHECK(r.out.events == 0u);
    rig_tick_at(&r, 30000u);
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD | LOCK_ALERT_EV_DOOR_REMIND));
    CHECK(r.out.long_open_events == 1u);
    CHECK(r.out.reminder_events == 1u);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);
    CHECK(r.out.dnd_silenced == 1u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.beep_rises == 0u);
    rig_tick_at(&r, 30000u + 150u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, 30000u + 300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, 60000u);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK(r.out.reminder_events == 2u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);
    CHECK(r.beep_rises == 0u);
    r.door_open = 0u;
    rig_tick_at(&r, 60050u);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);

    /* 勿扰中进入锁定：红灯与三次蜂鸣仍响，不被静音。 */
    rig_init(&r, "C3-lock", 0u);
    rig_set_time(&r, 1u, 23u, 0u);
    rig_tick_at(&r, 0u);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_PIN, 1000u) == 0);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_CARD, 1100u) == 0);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_FINGER, 1200u) == 0);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_PIN, 1300u) == 0);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_CARD, 1400u) == 0);
    t0 = 1400u;
    CHECK(r.out.dnd_silenced == 1u);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_LOCKOUT_ALARM);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 1u);
    rig_tick_at(&r, t0 + 300u);
    CHECK(r.out.dnd_silenced == 1u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, t0 + 500u);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 2u);
    rig_tick_at(&r, t0 + 800u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, t0 + 1000u);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 3u);
    rig_tick_at(&r, t0 + 1300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.beep_rises == 3u);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_KEY) == 0);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_VOICE) == 0);
}

/* ------------------------------------------------------------------ */
/* C4：久开与第 5 次错误同拍（优先级、倒计时、关门不解除锁定）            */
/* ------------------------------------------------------------------ */

static void test_c4(void)
{
    rig_t r;
    int i;

    printf("\n== C4 久开与锁定同拍 ==\n");

    rig_init(&r, "C4", 0u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);

    /* 前 4 次失败，间隔等待拒绝状态结束。 */
    for (i = 0; i < 4; i++)
    {
        uint32_t t_fail = 1000u + (uint32_t)i * 3000u;
        uint32_t t_end = t_fail + 2000u;
        CHECK(rig_auth_fail(&r, (lock_auth_method_t)(1 + (i % 3)), t_fail) == 0);
        CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_DENIED);
        CHECK(rig_auth_tick(&r, t_end) == 1);
        CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);
    }
    CHECK(lock_auth_fail_count(&r.auth) == 4u);
    CHECK(r.out.lockout_events == 0u);
    CHECK(r.out.long_open_events == 0u);
    CHECK(r.beep_rises == 0u);

    /* t=30000：第 5 次错误与久开 30 s 同拍。 */
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_CARD, 30000u) == 0);
    CHECK(lock_auth_is_locked_out(&r.auth) == 1);
    CHECK(r.out.events == (uint16_t)(LOCK_ALERT_EV_DOOR_LONG_RECORD |
                                     LOCK_ALERT_EV_DOOR_REMIND |
                                     LOCK_ALERT_EV_LOCKOUT_ALARM));
    CHECK(r.out.long_open_events == 1u);
    CHECK(r.out.reminder_events == 1u);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.door_long_active == 1u); /* 久开状态仍成立，倒计时继续 */
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED); /* 红灯优先于黄闪 */
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 1u);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_KEY) == 0);

    /* 只输出异常节奏：300 ms 响 / 200 ms 停，三次；无久开短鸣混入。 */
    rig_tick_at(&r, 30299u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, 30300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_LOCKOUT);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, 30500u);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 2u);
    rig_tick_at(&r, 30800u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, 31000u);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 3u);
    rig_tick_at(&r, 31299u);
    CHECK(r.out.beep_on == 1u);
    rig_tick_at(&r, 31300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.beep_rises == 3u);
    CHECK(r.beep_falls == 3u);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(lock_alert_normal_allowed(&r.out, LOCK_ALERT_NORMAL_KEY) == 0);

    /* 60 s：久开周期照常到点，但锁定状态优先，不响久开提示；提醒次数照记。 */
    rig_tick_at(&r, 59999u);
    CHECK(r.out.events == 0u);
    CHECK(r.out.reminder_events == 1u);
    rig_tick_at(&r, 60000u);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK(r.out.long_open_events == 1u);
    CHECK(r.out.reminder_events == 2u);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.beep_rises == 3u);

    /* 关门不清除锁定：久开黄闪与提醒消失并产生一次恢复边沿，红灯继续，直到 60 s 锁定到期。 */
    r.door_open = 0u;
    rig_tick_at(&r, 60050u);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECOVER);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.lockout_events == 1u);
    CHECK(lock_auth_is_locked_out(&r.auth) == 1);

    CHECK(rig_auth_tick(&r, 89999u) == 0);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_LOCKOUT);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);

    CHECK(rig_auth_tick(&r, 90000u) == 1);
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(r.out.events == 0u);
    CHECK(r.out.lockout_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);

    /* C4b：锁定期间久开 60 s 到点被抑制，但周期不重置；90 s 锁定到期后按原周期恢复提醒。 */
    rig_init(&r, "C4b", 0u);
    r.door_open = 1u;
    rig_tick_at(&r, 0u);
    for (i = 0; i < 4; i++)
    {
        uint32_t t_fail = 1000u + (uint32_t)i * 3000u;
        CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_PIN, t_fail) == 0);
        CHECK(rig_auth_tick(&r, t_fail + 2000u) == 1);
    }
    CHECK(lock_auth_fail_count(&r.auth) == 4u);
    CHECK(rig_auth_fail(&r, LOCK_AUTH_METHOD_CARD, 30000u) == 0);
    CHECK(r.out.lockout_events == 1u);
    CHECK(r.out.reminder_events == 1u);
    rig_tick_at(&r, 31300u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.beep_rises == 1u); /* 30000 起始脉冲已采样；中间脉冲见 C4/C2 边界用例 */

    rig_tick_at(&r, 60000u); /* 仍在锁定：到点被抑制 */
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK(r.out.reminder_events == 2u);
    CHECK(r.out.lockout_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_RED);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.beep_rises == 1u);

    CHECK(rig_auth_tick(&r, 90000u) == 1); /* 锁定到期，与久开 90 s 到点同拍 */
    CHECK(lock_auth_state(&r.auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(r.out.events == (uint16_t)LOCK_ALERT_EV_DOOR_REMIND);
    CHECK(r.out.long_open_events == 1u);
    CHECK(r.out.reminder_events == 3u);
    CHECK(r.out.lockout_active == 0u);
    CHECK(r.out.door_long_active == 1u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_YELLOW_BLINK);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_DOOR_LONG);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 2u);
    rig_tick_at(&r, 90150u);
    CHECK(r.out.beep_on == 0u);
    rig_tick_at(&r, 90300u);
    CHECK(r.out.beep_on == 1u);
    CHECK(r.beep_rises == 3u);
    rig_tick_at(&r, 90450u);
    CHECK(r.out.beep_owner == LOCK_ALERT_BEEP_NONE);
    CHECK(r.out.beep_on == 0u);
    CHECK(r.out.lockout_events == 1u);
    r.door_open = 0u;
    rig_tick_at(&r, 90500u);
    CHECK(r.out.door_long_active == 0u);
    CHECK(r.out.rgb == LOCK_ALERT_RGB_NONE);
}

int main(void)
{
    test_c1();
    test_c2();
    test_c3();
    test_c4();

    printf("\ntest_lock_alert: %d/%d checks passed, %d failed\n",
           g_checks - g_failures, g_checks, g_failures);
    if (g_failures != 0)
    {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: PASS\n");
    return 0;
}
