#if defined(LOCK_INTEG) || defined(LOCK_ALERT_HOST_TEST)
/*
 * lock_alert_port —— 门久开 / 锁定报警 / 夜间勿扰的整机适配层实现（纯 C）。
 * 语义与 05 事件出口边界见 lock_alert_port.h 与 docs/27 §5。
 *
 * 本层只做「读来源 + 组输入 + 透出仲裁结果 + 输出事件」，不重复实现任何裁决/计数：
 *   - 门态取 hall_sensor 已去抖稳定态：NEAR=开门、FAR=关门（按 docs/17 / lock_integ 演示约定）；
 *   - 锁定取 lock_auth 完整状态，边沿由 lock_alert 内部识别；
 *   - 时间用注入的可信本地时分，或 Unix 秒经显式时区偏移换算成本地时分。
 */
#include <stddef.h>
#include <string.h>

#include "lock_alert_port.h"
#include "rtc_time.h"

void lock_alert_port_init(lock_alert_port_t *p, uint32_t now_ms)
{
    if (p == NULL)
    {
        return;
    }
    memset(p, 0, sizeof(*p));
    lock_alert_init(&p->alert, now_ms);
    p->prev_owner = LOCK_ALERT_BEEP_NONE;
    p->time_known = 0u;
    p->hour = 12u;
    p->minute = 0u;
}

void lock_alert_port_bind_sources(lock_alert_port_t *p,
                                  const hall_sensor_t *hall,
                                  const lock_auth_t *auth)
{
    if (p == NULL)
    {
        return;
    }
    p->hall = hall;
    p->auth = auth;
}

void lock_alert_port_set_time_of_day(lock_alert_port_t *p, uint8_t time_known,
                                     uint8_t hour, uint8_t minute)
{
    if (p == NULL)
    {
        return;
    }
    p->use_unix = 0u;
    p->unix_sec = 0u;
    p->time_known = (time_known != 0u) ? 1u : 0u;
    p->hour = hour;
    p->minute = minute;
}

void lock_alert_port_set_unix_tz(lock_alert_port_t *p, uint32_t unix_sec, int32_t tz_offset_min)
{
    if (p == NULL)
    {
        return;
    }
    p->use_unix = 1u;
    p->unix_sec = unix_sec;
    p->tz_offset_min = tz_offset_min;
}

void lock_alert_port_set_unix(lock_alert_port_t *p, uint32_t unix_sec)
{
    /* 兼容入口：按 UTC 时区（offset=0）拆分。非 UTC 部署请用 set_unix_tz / set_time_of_day。 */
    lock_alert_port_set_unix_tz(p, unix_sec, 0);
}

void lock_alert_port_set_dnd(lock_alert_port_t *p, lock_alert_dnd_t mode)
{
    if (p == NULL)
    {
        return;
    }
    lock_alert_set_dnd(&p->alert, mode);
}

lock_alert_dnd_t lock_alert_port_get_dnd(const lock_alert_port_t *p)
{
    if (p == NULL)
    {
        return LOCK_ALERT_DND_AUTO;
    }
    return lock_alert_get_dnd(&p->alert);
}

void lock_alert_port_set_event_sink(lock_alert_port_t *p,
                                    lock_alert_port_event_fn fn, void *ctx)
{
    if (p == NULL)
    {
        return;
    }
    p->event_fn = fn;
    p->event_ctx = ctx;
}

/* 由 hall 稳定态映射门态：靠近(NEAR)=开门，远离(FAR)=关门，UNKNOWN=未知。 */
static void la_port_read_door(const lock_alert_port_t *p, uint8_t *known, uint8_t *open)
{
    hall_state_t hs;

    *known = 0u;
    *open = 0u;
    if (p->hall == NULL)
    {
        return;
    }
    hs = hall_sensor_state(p->hall);
    if (hs == HALL_STATE_UNKNOWN)
    {
        return; /* 未知门态不报警，不得推断为开或关 */
    }
    *known = 1u;
    *open = (hs == HALL_STATE_NEAR) ? 1u : 0u;
}

/* 解析可信本地时分：unix 模式下把 UTC 秒 + 时区偏移后按日历拆分，失败按时间未知。 */
static void la_port_read_time(const lock_alert_port_t *p, uint8_t *tk, uint8_t *hh, uint8_t *mm)
{
    if (p->use_unix == 0u)
    {
        *tk = p->time_known;
        *hh = p->hour;
        *mm = p->minute;
        return;
    }
    if (p->unix_sec != 0u)
    {
        /* UTC 秒是绝对时刻；加本地时区偏移得到本地“日历时刻”，rtc_time 的 UTC 拆分本身不变。 */
        int64_t local_sec = (int64_t)p->unix_sec + (int64_t)p->tz_offset_min * 60;
        uint32_t y = 0u;
        uint32_t mo = 0u;
        uint32_t d = 0u;
        uint32_t h = 0u;
        uint32_t mi = 0u;
        uint32_t s = 0u;

        if ((local_sec >= 0) && (local_sec <= (int64_t)0xFFFFFFFFLL) &&
            (rtc_time_from_unix((uint32_t)local_sec, &y, &mo, &d, &h, &mi, &s) == RTC_TIME_OK))
        {
            *tk = 1u;
            *hh = (uint8_t)h;
            *mm = (uint8_t)mi;
            return;
        }
    }
    *tk = 0u;
    *hh = 0u;
    *mm = 0u;
}

void lock_alert_port_tick(lock_alert_port_t *p, uint32_t now_ms,
                          lock_alert_port_out_t *out)
{
    lock_alert_in_t in;
    lock_alert_out_t lo;
    uint8_t door_known = 0u;
    uint8_t door_open = 0u;
    uint8_t tk = 0u;
    uint8_t hh = 0u;
    uint8_t mm = 0u;

    if (out == NULL)
    {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (p == NULL)
    {
        return;
    }
    if (p->alert.inited == 0u)
    {
        lock_alert_init(&p->alert, now_ms);
    }

    la_port_read_door(p, &door_known, &door_open);
    la_port_read_time(p, &tk, &hh, &mm);

    memset(&in, 0, sizeof(in));
    in.now_ms = now_ms;
    in.door_known = door_known;
    in.door_open = door_open;
    in.auth_state = (p->auth != NULL) ? lock_auth_state(p->auth) : LOCK_AUTH_STATE_IDLE;
    in.time_known = tk;
    in.hour = hh;
    in.minute = mm;

    lock_alert_tick(&p->alert, &in, &lo);

    if (lo.events != 0u)
    {
        p->event_batches++;
        if (p->event_fn != NULL)
        {
            p->event_sink_hits++;
            p->event_fn(p->event_ctx, lo.events, now_ms);
        }
    }

    out->lo = lo;
    out->beep_release = ((p->prev_owner != LOCK_ALERT_BEEP_NONE) &&
                         (lo.beep_owner == LOCK_ALERT_BEEP_NONE)) ? 1u : 0u;
    out->normal_allowed = (uint8_t)(lock_alert_normal_allowed(&lo, LOCK_ALERT_NORMAL_KEY) != 0);
    out->door_known = door_known;
    out->door_open = door_open;

    p->prev_owner = lo.beep_owner;
}

int lock_alert_port_events_label(uint16_t events, char *buf, size_t cap)
{
    size_t pos = 0u;
    int first = 1;

    if (buf == NULL || cap == 0u)
    {
        return -1;
    }

    /* 简单顺序拼接，保证与 test_lock_alert 时间线标签一致。 */
#define LA_PORT_APPEND(str)                                                    \
    do                                                                         \
    {                                                                          \
        const char *s_ = (str);                                                \
        if (first == 0)                                                        \
        {                                                                      \
            if ((pos + 1u) >= cap) { buf[cap - 1u] = '\0'; return -1; }        \
            buf[pos++] = '|';                                                  \
        }                                                                      \
        while (*s_ != '\0')                                                    \
        {                                                                      \
            if ((pos + 1u) >= cap) { buf[cap - 1u] = '\0'; return -1; }        \
            buf[pos++] = *s_;                                                  \
            s_++;                                                              \
        }                                                                      \
        first = 0;                                                             \
    } while (0)

    if ((events & (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECORD) != 0u) { LA_PORT_APPEND("DOOR_LONG_RECORD"); }
    if ((events & (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECOVER) != 0u) { LA_PORT_APPEND("DOOR_LONG_RECOVER"); }
    if ((events & (uint16_t)LOCK_ALERT_EV_DOOR_REMIND) != 0u)      { LA_PORT_APPEND("REMIND"); }
    if ((events & (uint16_t)LOCK_ALERT_EV_LOCKOUT_ALARM) != 0u)    { LA_PORT_APPEND("LOCKOUT_ALARM"); }

#undef LA_PORT_APPEND

    buf[pos] = '\0';
    return (int)pos;
}
#endif /* LOCK_INTEG || LOCK_ALERT_HOST_TEST */
