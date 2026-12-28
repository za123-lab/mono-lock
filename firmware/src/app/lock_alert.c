#if defined(LOCK_INTEG) || defined(LOCK_ALERT_HOST_TEST)
/*
 * 门久开提醒、异常锁定报警、蜂鸣节奏与夜间勿扰实现（纯 C）。说明见 lock_alert.h。
 *
 * 不阻塞、不延时：每拍只做状态比较并按 now_ms 计算蜂鸣电平。
 */
#include <stddef.h>
#include <string.h>
#include "lock_alert.h"

/* 到期判断：|now - deadline| < 2^31 时对 uint32 毫秒回绕安全。 */
static int la_reached(uint32_t now_ms, uint32_t deadline_ms)
{
    return ((int32_t)(now_ms - deadline_ms)) >= 0 ? 1 : 0;
}

static void la_sat_inc(uint32_t *v)
{
    if (*v < 0xFFFFFFFFu)
    {
        (*v)++;
    }
}

static void la_sat_add(uint32_t *v, uint32_t add)
{
    if (add > (0xFFFFFFFFu - *v))
    {
        *v = 0xFFFFFFFFu;
    }
    else
    {
        *v += add;
    }
}

static void la_beep_stop(lock_alert_t *a)
{
    a->beep_owner = (uint8_t)LOCK_ALERT_BEEP_NONE;
    a->beep_start_ms = 0u;
}

static void la_beep_start(lock_alert_t *a, lock_alert_beep_owner_t owner, uint32_t now_ms)
{
    a->beep_owner = (uint8_t)owner;
    a->beep_start_ms = now_ms;
}

/*
 * 计算蜂鸣节奏在 elapsed_ms 处的电平。
 * 返回 1=响，0=停；*done 置 1 表示整个节奏已结束（含最后一声之后）。
 */
static uint8_t la_beep_level(uint8_t owner, uint32_t elapsed_ms, uint8_t *done)
{
    uint32_t on_ms;
    uint32_t off_ms;
    uint32_t pulses;
    uint32_t period;
    uint32_t total;
    uint32_t idx;
    uint32_t within;

    *done = 0u;
    if (owner == (uint8_t)LOCK_ALERT_BEEP_DOOR_LONG)
    {
        on_ms = LOCK_ALERT_REMIND_ON_MS;
        off_ms = LOCK_ALERT_REMIND_OFF_MS;
        pulses = LOCK_ALERT_REMIND_BEEPS;
    }
    else if (owner == (uint8_t)LOCK_ALERT_BEEP_LOCKOUT)
    {
        on_ms = LOCK_ALERT_LOCKOUT_ON_MS;
        off_ms = LOCK_ALERT_LOCKOUT_OFF_MS;
        pulses = LOCK_ALERT_LOCKOUT_BEEPS;
    }
    else
    {
        *done = 1u;
        return 0u;
    }

    period = on_ms + off_ms;
    total = pulses * on_ms + (pulses - 1u) * off_ms;
    if (elapsed_ms >= total)
    {
        *done = 1u;
        return 0u;
    }
    idx = elapsed_ms / period;
    within = elapsed_ms % period;
    return ((idx < pulses) && (within < on_ms)) ? 1u : 0u;
}

void lock_alert_init(lock_alert_t *a, uint32_t now_ms)
{
    if (a == NULL)
    {
        return;
    }
    memset(a, 0, sizeof(*a));
    a->inited = 1u;
    a->dnd_mode = (uint8_t)LOCK_ALERT_DND_AUTO;
    a->open_delay_ms = LOCK_ALERT_OPEN_DELAY_MS;
    a->open_repeat_ms = LOCK_ALERT_OPEN_REPEAT_MS;
    (void)now_ms;
}

void lock_alert_set_dnd(lock_alert_t *a, lock_alert_dnd_t mode)
{
    if (a == NULL)
    {
        return;
    }
    if ((mode != LOCK_ALERT_DND_OFF) && (mode != LOCK_ALERT_DND_ON) &&
        (mode != LOCK_ALERT_DND_AUTO))
    {
        return;
    }
    a->dnd_mode = (uint8_t)mode;
}

lock_alert_dnd_t lock_alert_get_dnd(const lock_alert_t *a)
{
    if (a == NULL)
    {
        return LOCK_ALERT_DND_AUTO;
    }
    return (lock_alert_dnd_t)a->dnd_mode;
}

void lock_alert_set_long_open(lock_alert_t *a, uint32_t delay_ms, uint32_t repeat_ms)
{
    if (a == NULL)
    {
        return;
    }
    /* 超过有符号半周期（>= 2^31）会使到期差值比较失真：整次调用忽略，保留原配置。 */
    if ((delay_ms > LOCK_ALERT_LONG_OPEN_MAX_MS) || (repeat_ms > LOCK_ALERT_LONG_OPEN_MAX_MS))
    {
        return;
    }
    a->open_delay_ms = (delay_ms != 0u) ? delay_ms : LOCK_ALERT_OPEN_DELAY_MS;
    a->open_repeat_ms = (repeat_ms != 0u) ? repeat_ms : LOCK_ALERT_OPEN_REPEAT_MS;
}

int lock_alert_dnd_silenced(lock_alert_dnd_t mode, uint8_t time_known,
                            uint8_t hour, uint8_t minute)
{
    if (mode == LOCK_ALERT_DND_ON)
    {
        return 1;
    }
    if (mode != LOCK_ALERT_DND_AUTO)
    {
        return 0;
    }
    if (time_known == 0u)
    {
        return 0; /* 时间未知按日间处理 */
    }
    if ((hour >= 24u) || (minute >= 60u))
    {
        return 0; /* 非法本地时间同样按日间，避免误静音报警 */
    }
    if ((hour >= LOCK_ALERT_DND_START_HOUR) || (hour < LOCK_ALERT_DND_END_HOUR))
    {
        return 1; /* [22:00, 24:00) 与 [00:00, 07:00) */
    }
    return 0;
}

void lock_alert_tick(lock_alert_t *a, const lock_alert_in_t *in, lock_alert_out_t *out)
{
    uint16_t events = 0u;
    uint8_t dnd = 0u;
    uint8_t door_due = 0u;
    uint8_t locked = 0u;
    uint8_t done = 0u;
    uint8_t level = 0u;
    uint32_t now;

    if (out == NULL)
    {
        return;
    }
    memset(out, 0, sizeof(*out));
    if ((a == NULL) || (in == NULL))
    {
        return;
    }
    if (a->inited == 0u)
    {
        lock_alert_init(a, in->now_ms);
    }
    now = in->now_ms;

    dnd = (uint8_t)lock_alert_dnd_silenced((lock_alert_dnd_t)a->dnd_mode,
                                           in->time_known, in->hour, in->minute);

    /* 勿扰静音门久开声：立即停掉正在响的久开节奏；锁定报警不受影响。 */
    if ((dnd != 0u) && (a->beep_owner == (uint8_t)LOCK_ALERT_BEEP_DOOR_LONG))
    {
        la_beep_stop(a);
    }

    /* ---------------- 门态与久开计时（只认真实门态，不看认证/回锁状态） ---------------- */
    if (in->door_known == 0u)
    {
        /* 未知门态不报警；若此前在提醒中，停止提示与蜂鸣。 */
        if (a->beep_owner == (uint8_t)LOCK_ALERT_BEEP_DOOR_LONG)
        {
            la_beep_stop(a);
        }
        a->door_known = 0u;
        a->door_open = 0u;
        a->door_episode = 0u;
        a->long_open_active = 0u;
        a->long_open_recorded = 0u;
        a->next_remind_ms = 0u;
    }
    else if (in->door_open != 0u)
    {
        if ((a->door_known == 0u) || (a->door_open == 0u))
        {
            /* 门关/未知 -> 开：开始一次新的开门回合。 */
            a->door_known = 1u;
            a->door_open = 1u;
            a->door_episode = 1u;
            a->long_open_active = 0u;
            a->long_open_recorded = 0u;
            a->open_since_ms = now;
            a->next_remind_ms = now + a->open_delay_ms;
        }
        else
        {
            a->door_known = 1u;
            a->door_open = 1u;
        }

        if ((a->door_episode != 0u) && (la_reached(now, a->next_remind_ms) != 0))
        {
            uint32_t repeat = a->open_repeat_ms;
            uint32_t delta;
            uint32_t due;

            if (a->long_open_active == 0u)
            {
                a->long_open_active = 1u;
                a->long_open_recorded = 1u;
                events |= (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECORD;
                la_sat_inc(&a->long_open_events);
            }
            /* 从首个到点起按 repeat 对齐；跨过多个周期时逐个计入提醒次数。 */
            delta = (uint32_t)(now - a->next_remind_ms);
            due = (delta / repeat) + 1u;
            if (due > 1024u)
            {
                due = 1024u; /* 防御异常大跳变，剩余周期下一拍继续结算 */
            }
            la_sat_add(&a->reminder_events, due);
            events |= (uint16_t)LOCK_ALERT_EV_DOOR_REMIND;
            a->next_remind_ms += due * repeat;
            door_due = 1u;
        }
    }
    else
    {
        /* 关门：本次久开若已产生记录，则本拍产生一次恢复边沿（每次开门至多一次，见 docs/04 §4.2
         * ALERT）；再清除久开提醒、黄灯与蜂鸣。锁定状态不受影响。 */
        if (a->long_open_recorded != 0u)
        {
            events |= (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECOVER;
        }
        if (a->beep_owner == (uint8_t)LOCK_ALERT_BEEP_DOOR_LONG)
        {
            la_beep_stop(a);
        }
        a->door_known = 1u;
        a->door_open = 0u;
        a->door_episode = 0u;
        a->long_open_active = 0u;
        a->long_open_recorded = 0u;
        a->next_remind_ms = 0u;
    }

    /* ---------------- 异常锁定：只看 lock_auth 状态边沿，不建第二套失败计数 ---------------- */
    locked = (in->auth_state == LOCK_AUTH_STATE_LOCKOUT) ? 1u : 0u;
    if (locked != 0u)
    {
        a->lockout_active = 1u;
        if (a->lockout_prev == 0u)
        {
            /* 进入锁定：红灯 + 三次蜂鸣；抢占正在进行的久开节奏。 */
            la_sat_inc(&a->lockout_events);
            events |= (uint16_t)LOCK_ALERT_EV_LOCKOUT_ALARM;
            la_beep_start(a, LOCK_ALERT_BEEP_LOCKOUT, now);
        }
    }
    else
    {
        a->lockout_active = 0u;
        if (a->beep_owner == (uint8_t)LOCK_ALERT_BEEP_LOCKOUT)
        {
            la_beep_stop(a);
        }
    }
    a->lockout_prev = locked;

    /* ---------------- 久开蜂鸣启动：仅无锁定、非勿扰且未被锁定节奏占用 ---------------- */
    if ((door_due != 0u) && (a->lockout_active == 0u) && (dnd == 0u) &&
        (a->beep_owner != (uint8_t)LOCK_ALERT_BEEP_LOCKOUT))
    {
        la_beep_start(a, LOCK_ALERT_BEEP_DOOR_LONG, now);
    }

    /* ---------------- 推进当前蜂鸣节奏到 now ---------------- */
    if (a->beep_owner != (uint8_t)LOCK_ALERT_BEEP_NONE)
    {
        uint32_t elapsed = (uint32_t)(now - a->beep_start_ms);

        level = la_beep_level(a->beep_owner, elapsed, &done);
        if (done != 0u)
        {
            la_beep_stop(a);
            level = 0u;
        }
    }

    /* ---------------- 输出（优先级：异常锁定 > 久开提醒 > 普通反馈） ---------------- */
    out->events = events;
    out->dnd_silenced = dnd;
    out->door_long_active = a->long_open_active;
    out->lockout_active = a->lockout_active;
    out->beep_owner = (lock_alert_beep_owner_t)a->beep_owner;
    out->beep_on = level;
    if (a->lockout_active != 0u)
    {
        out->rgb = LOCK_ALERT_RGB_RED;
    }
    else if (a->long_open_active != 0u)
    {
        out->rgb = LOCK_ALERT_RGB_YELLOW_BLINK;
    }
    else
    {
        out->rgb = LOCK_ALERT_RGB_NONE;
    }
    out->long_open_events = a->long_open_events;
    out->reminder_events = a->reminder_events;
    out->lockout_events = a->lockout_events;
}

int lock_alert_normal_allowed(const lock_alert_out_t *out, lock_alert_normal_t kind)
{
    (void)kind;
    if (out == NULL)
    {
        return 0;
    }
    if (out->dnd_silenced != 0u)
    {
        return 0; /* 勿扰静音普通按键、成功音、语音与普通提示 */
    }
    if (out->lockout_active != 0u)
    {
        return 0; /* 异常锁定最高优先级，普通反馈让位 */
    }
    if (out->beep_owner != LOCK_ALERT_BEEP_NONE)
    {
        return 0; /* 同一时刻只输出一种蜂鸣节奏 */
    }
    return 1;
}
#endif /* LOCK_INTEG || LOCK_ALERT_HOST_TEST */
