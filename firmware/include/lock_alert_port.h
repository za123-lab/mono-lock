#ifndef LOCK_ALERT_PORT_H
#define LOCK_ALERT_PORT_H

#include <stdint.h>
#include <stddef.h>

#include "hall_sensor.h"
#include "lock_auth.h"
#include "lock_alert.h"

/*
 * lock_alert_port —— 门久开 / 异常锁定报警 / 夜间勿扰的「整机适配层」（Agent 04，docs/27 §5、docs/30 L3）。
 *
 * 职责（只做适配与仲裁，不重复实现裁决）：
 *   1. 门态对接：每拍读取 hall_sensor 已去抖的稳定态，按整机安装方向映射
 *      「靠近=开门、远离=关门」；UNKNOWN 视为门态未知，door_known=0，绝不推断成开或关，
 *      未知门态不报警。
 *   2. 锁定边沿对接：每拍把 lock_auth 的完整状态原样交给 lock_alert，边沿由 lock_alert
 *      内部识别（LOCKOUT 持续期间每拍都传 LOCKOUT），本层不建第二套失败计数。
 *   3. 可信时间对接：勿扰按「本地时间」判定。优先 set_time_of_day 直接注入可信本地时分；
 *      若只有 Unix 秒，用 set_unix_tz 显式给本地时区偏移（分钟，东八区=+480），内部把
 *      UTC 秒加偏移后经 rtc_time_from_unix 拆分成本地时分——rtc_time 的 UTC 基准不变。
 *      set_unix 等价 set_unix_tz(sec, 0)，即按 UTC 时区；非 UTC 部署勿用它做勿扰判定。
 *      unix=0 或换算失败按时间未知，自动勿扰按日间处理。
 *   4. 声光仲裁：把 lock_alert 的 rgb / beep_owner / beep_on 直接透出，并额外给出
 *      normal_allowed（普通反馈是否可发声，供 01 决定是否启动旧 beep_timer）与
 *      beep_release（本拍 owner 由非 NONE 回到 NONE，上层需当拍关断蜂鸣器）。
 *   5. 事件出口对接：本拍产生的门久开 / 锁定报警边沿，经注册的事件 sink 回调输出（供
 *      01 接到串口脱敏事件行或后续协议扩展）。事件本身用 events_label() 生成脱敏标签。
 *
 * 与 05 事件出口的边界（docs/04 §4.2 缺口，交 01 协调，禁止擅改协议）：
 *   - 05 lock_event_window 只承载「认证事件」（method P/R/F/U/T + result OK/DENY），
 *     不承载门久开提醒与锁定报警；v6 协议事件表当前亦无此类 op。因此本层不把告警事件
 *     塞进认证事件窗口（会污染考勤与事件语义），只通过独立 sink 输出，等 01 决定扩展
 *     协议或落到本地脱敏日志。详见 docs/27 §5「04 收尾·事件出口缺口」。
 *
 * 纯 C：无 HAL / RTOS / 动态分配 / 阻塞延时；不引用任何引脚宏。a/in 时间单位 uint32 毫秒，
 * 到期比较由 lock_alert 内部按有符号差值处理（单次跨度 < 2^31 ms 回绕安全）。
 */

/* 单拍事件 sink：events 为 LOCK_ALERT_EV_* 位掩码（本拍非 0 才回调），now_ms 为当前单调毫秒。 */
typedef void (*lock_alert_port_event_fn)(void *ctx, uint16_t events, uint32_t now_ms);

typedef struct
{
    lock_alert_t alert;              /* 04 原始状态机 */
    const hall_sensor_t *hall;       /* 只读引用：已去抖门态来源（可为 NULL） */
    const lock_auth_t *auth;         /* 只读引用：完整认证/锁定状态来源（可为 NULL） */
    uint8_t  time_known;             /* 1=下面的 hour/minute 可信（set_time_of_day 模式） */
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  use_unix;               /* 1=使用 unix_sec 经 rtc_time 换算时分 */
    uint32_t unix_sec;               /* 0=时间未知（绝对时刻，UTC 基准） */
    int32_t  tz_offset_min;          /* Unix 入口的本地时区偏移（分钟，东八区=+480） */
    lock_alert_beep_owner_t prev_owner; /* 上一拍蜂鸣归属（边沿释放判定） */
    lock_alert_port_event_fn event_fn;  /* 事件出口回调（可 NULL） */
    void *event_ctx;
    uint32_t event_batches;          /* 产生事件的拍数（含无 sink 时） */
    uint32_t event_sink_hits;        /* 实际回调 sink 次数 */
} lock_alert_port_t;

typedef struct
{
    lock_alert_out_t lo;             /* 04 原始输出：rgb/beep_owner/beep_on/events/累计计数 */
    uint8_t beep_release;            /* 1=本拍 owner 释放，上层须关断蜂鸣器 */
    uint8_t normal_allowed;          /* 1=普通反馈（按键音等）当前允许发声 */
    uint8_t door_known;              /* 本拍门态是否已知（0=未知，不报警） */
    uint8_t door_open;               /* 1=开门（靠近），0=关门（远离），仅在 door_known=1 有意义 */
} lock_alert_port_out_t;

/* 初始化：清零、默认勿扰 AUTO、门态未绑定、时间未知、无 sink。now_ms 供内部 lock_alert 初始化。 */
void lock_alert_port_init(lock_alert_port_t *p, uint32_t now_ms);

/* 绑定只读来源（hall/auth 生命周期由调用方保证；可传 NULL 表示暂无来源）。 */
void lock_alert_port_bind_sources(lock_alert_port_t *p,
                                  const hall_sensor_t *hall,
                                  const lock_auth_t *auth);

/* 直接注入可信本地时分（time_known=0 表示未知，hour/minute 忽略）。会关闭 unix 模式。 */
void lock_alert_port_set_time_of_day(lock_alert_port_t *p, uint8_t time_known,
                                     uint8_t hour, uint8_t minute);

/*
 * 注入 Unix 秒并显式给出本地时区偏移（分钟，东八区=+480），换算成本地时分用于勿扰判定。
 * unix_sec 为绝对时刻（UTC 基准，rtc_time 的 UTC 拆分不变）；本函数把 UTC 秒 + tz 偏移
 * 再按日历拆分为本地时分。unix_sec=0 或换算失败按时间未知（日间）。
 * 优先用 set_time_of_day 直接输入可信本地时分；非 UTC 部署若只有 Unix 秒，用本入口。
 */
void lock_alert_port_set_unix_tz(lock_alert_port_t *p, uint32_t unix_sec, int32_t tz_offset_min);

/* 兼容入口：等价 set_unix_tz(sec, 0)，即按 UTC 时区拆分。非 UTC 部署勿用它做勿扰判定。 */
void lock_alert_port_set_unix(lock_alert_port_t *p, uint32_t unix_sec);

/* 勿扰模式（默认 AUTO）。 */
void lock_alert_port_set_dnd(lock_alert_port_t *p, lock_alert_dnd_t mode);
lock_alert_dnd_t lock_alert_port_get_dnd(const lock_alert_port_t *p);

/* 注册事件出口（可 NULL 解除）。 */
void lock_alert_port_set_event_sink(lock_alert_port_t *p,
                                    lock_alert_port_event_fn fn, void *ctx);

/* 每拍推进（建议 10 ms，任务上下文串行调用）；p/out 不得为 NULL。 */
void lock_alert_port_tick(lock_alert_port_t *p, uint32_t now_ms,
                          lock_alert_port_out_t *out);

/*
 * 把 events 位掩码格式化为脱敏标签（供串口日志/交接时间线，不含任何凭据）：
 *   例 "DOOR_LONG_RECORD|REMIND|LOCKOUT_ALARM"。无事件写空串。
 * 返回写入长度（不含 NUL）；缓冲不足或参数非法返回 -1。
 */
int lock_alert_port_events_label(uint16_t events, char *buf, size_t cap);

#endif /* LOCK_ALERT_PORT_H */
