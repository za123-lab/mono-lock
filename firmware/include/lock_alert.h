#ifndef LOCK_ALERT_H
#define LOCK_ALERT_H

#include <stdint.h>
#include "lock_auth.h"

/*
 * 门久开提醒、异常锁定报警、蜂鸣节奏与夜间勿扰（Agent 04，docs/27 §5）。
 *
 * 纯 C 逻辑层：无 HAL / RTOS / 动态分配 / 阻塞延时；不引用引脚，不直接操作蜂鸣器、
 * RGB 或 TTS。时间由调用方以 uint32_t 毫秒注入；到期判断统一用有符号差值
 * ((int32_t)(now - deadline) >= 0)，调用方保证 now 单调且单次跨度 < 2^31 ms 时回绕安全。
 *
 * 输入：
 *   - 门态只取已去抖结果（hall_sensor 稳定态）；door_known=0（UNKNOWN）不报警。
 *   - 异常锁定只读 lock_auth 的状态（LOCKOUT），本模块不保存失败计数；仅在
 *     非 LOCKOUT -> LOCKOUT 的迁移上触发一次报警，锁定持续期间不重复起鸣。
 *   - 本地时间只用于勿扰判定；time_known=0 时按日间处理。
 *
 * 输出：
 *   - rgb：提示意图（NONE / YELLOW_BLINK / RED），由 01 接入现有 RGB。
 *   - beep_owner / beep_on：蜂鸣节奏归属与当前电平（优先级：LOCKOUT > DOOR_LONG）。
 *     仅 owner != NONE 时由本模块驱动蜂鸣器；owner 回到 NONE 的那一拍须关断。
 *   - events：本拍产生的边沿事件（同一拍可同时记录久开与锁定报警，但节奏只输出锁定）。
 *   - dnd_silenced：本次判定是否静音普通声音（不静音灯光，也不静音锁定报警）。
 *   - 普通反馈是否放行用 lock_alert_normal_allowed() 查询；勿扰、异常锁定或高优先级
 *     节奏占用蜂鸣器时返回 0。
 *
 * 语义（docs/27 §5）：
 *   1. 门稳定打开达 open_delay_ms（默认 30000）：黄灯闪烁 + 两次短鸣（每次 150 ms，
 *      间隔 150 ms）；以后每 open_repeat_ms（默认 30000）提醒一次。同一次开门只记录
 *      一条久开事件（EV_DOOR_LONG_RECORD）；每次到点记一次提醒（EV_DOOR_REMIND，
 *      含被勿扰静音或被更高优先级抢占的到点）。
 *   2. 关门立即清除久开提醒、黄灯与久开蜂鸣；5 s 自动回锁不影响门态计时。
 *   3. 进入 lock_auth LOCKOUT：红灯 + 三次蜂鸣（每次 300 ms，间隔 200 ms）。
 *   4. 勿扰 OFF / ON / AUTO；AUTO 在 [22:00, 07:00) 静音普通按键、成功音、语音与
 *      门久开声音；时间未知按日间。勿扰保留灯光与异常锁定报警。
 *   5. 优先级：异常锁定 > 久开提醒 > 普通反馈；同一时刻只输出一种蜂鸣节奏。
 *      被抢占的久开蜂鸣不补播，但久开周期与下次提醒时刻不重置。
 *
 * 与 01 的接口约定：
 *   - 本头是 lock_alert_t / lock_alert_init / lock_alert_tick / lock_alert_out_t 的唯一声明
 *     来源；lock_iface.h 只能 #include "lock_alert.h"，不得再前置声明同名类型或函数。
 *   - 01 每拍在 lock_auth_tick() 之后把 lock_auth_state(&s_auth) 的完整状态写入
 *     in.auth_state（LOCKOUT 持续期间每拍都传 LOCKOUT），不要把「进入锁定」单拍脉冲当持续态，
 *     否则后续两次蜂鸣会被误停；边沿由本模块内部识别，不建第二套失败计数。
 *   - 门态传 hall_sensor 已去抖稳态：door_known=(hall_sensor_state()!=HALL_STATE_UNKNOWN)，
 *     door_open 按整机磁铁安装方向映射（开=1）；未知门态不得推断为关门或开门。
 *   - 蜂鸣器归本模块的时刻为 out.beep_owner != LOCK_ALERT_BEEP_NONE：每拍将
 *     out.beep_on 写 bsp_beep_set()，同时清除旧普通蜂鸣 beep_timer，避免旧定时器截断报警；
 *     owner 回到 NONE 的当拍由 01 关断蜂鸣器并交回普通反馈。
 *   - 勿扰用 lock_alert_set_dnd() 设置；普通按键/成功音/语音/普通提示起鸣前查
 *     lock_alert_normal_allowed(&out, kind)，被静音或让位时不启动旧 integ_beep。
 */
#define LOCK_ALERT_OPEN_DELAY_MS    30000u /* 稳定开门后首次久开提醒阈值 */
#define LOCK_ALERT_OPEN_REPEAT_MS   30000u /* 久开提醒重复周期 */
#define LOCK_ALERT_LONG_OPEN_MAX_MS 0x7FFFFFFFu /* 可配置上限：<2^31，保证有符号差值比较有效 */
#define LOCK_ALERT_REMIND_ON_MS     150u   /* 久开短鸣：每次响 150 ms */
#define LOCK_ALERT_REMIND_OFF_MS    150u   /* 久开短鸣：间隔 150 ms */
#define LOCK_ALERT_REMIND_BEEPS     2u     /* 久开短鸣次数 */
#define LOCK_ALERT_LOCKOUT_ON_MS    300u   /* 锁定报警：每次响 300 ms */
#define LOCK_ALERT_LOCKOUT_OFF_MS   200u   /* 锁定报警：间隔 200 ms */
#define LOCK_ALERT_LOCKOUT_BEEPS    3u     /* 锁定报警次数 */
#define LOCK_ALERT_DND_START_HOUR   22u    /* 自动勿扰开始（含） */
#define LOCK_ALERT_DND_END_HOUR     7u     /* 自动勿扰结束（不含） */

typedef enum
{
    LOCK_ALERT_DND_OFF = 0,
    LOCK_ALERT_DND_ON = 1,
    LOCK_ALERT_DND_AUTO = 2 /* 默认 */
} lock_alert_dnd_t;

typedef enum
{
    LOCK_ALERT_RGB_NONE = 0,
    LOCK_ALERT_RGB_YELLOW_BLINK = 1, /* 久开提醒：黄灯闪烁 */
    LOCK_ALERT_RGB_RED = 2           /* 异常锁定：红灯 */
} lock_alert_rgb_t;

typedef enum
{
    LOCK_ALERT_BEEP_NONE = 0,
    LOCK_ALERT_BEEP_DOOR_LONG = 1, /* 久开短鸣节奏（本模块驱动） */
    LOCK_ALERT_BEEP_LOCKOUT = 2    /* 锁定报警节奏（本模块驱动） */
} lock_alert_beep_owner_t;

typedef enum
{
    LOCK_ALERT_NORMAL_KEY = 1,     /* 普通按键音 */
    LOCK_ALERT_NORMAL_SUCCESS = 2, /* 成功音 */
    LOCK_ALERT_NORMAL_VOICE = 3,   /* 普通语音 */
    LOCK_ALERT_NORMAL_PROMPT = 4   /* 其他普通反馈短鸣 */
} lock_alert_normal_t;

#define LOCK_ALERT_EV_DOOR_LONG_RECORD 0x0001u /* 本次开门首次达到久开阈值：只记录一条 */
#define LOCK_ALERT_EV_DOOR_REMIND      0x0002u /* 久开提醒到点（每 30 s 一次，含首次） */
#define LOCK_ALERT_EV_LOCKOUT_ALARM    0x0004u /* 进入 LOCKOUT：红灯 + 三次蜂鸣 */
#define LOCK_ALERT_EV_DOOR_LONG_RECOVER 0x0008u /* 确认关门且本次久开已产生记录：只恢复一次（docs/04 §4.2 ALERT） */

typedef struct
{
    uint32_t now_ms;
    uint8_t door_known;              /* 1=door_open 有效（已去抖） */
    uint8_t door_open;               /* 1=门开；0=门关 */
    lock_auth_state_t auth_state;    /* 直接读取 lock_auth 状态 */
    uint8_t time_known;              /* 1=本地时间可信 */
    uint8_t hour;                    /* 0..23，time_known=0 时忽略 */
    uint8_t minute;                  /* 0..59，time_known=0 时忽略 */
} lock_alert_in_t;

typedef struct
{
    lock_alert_rgb_t rgb;            /* 当前提示色意图（按优先级裁决后） */
    lock_alert_beep_owner_t beep_owner; /* 当前蜂鸣节奏归属 */
    uint8_t beep_on;                 /* 0/1；owner != NONE 时为模块要求电平 */
    uint8_t dnd_silenced;            /* 1=勿扰静音普通声音 */
    uint8_t door_long_active;        /* 1=久开提醒已触发且门仍开 */
    uint8_t lockout_active;          /* 1=lock_auth 处于 LOCKOUT */
    uint16_t events;                 /* LOCK_ALERT_EV_* 位掩码（本拍边沿） */
    uint32_t long_open_events;       /* 累计记录久开事件条数（每次开门至多 +1） */
    uint32_t reminder_events;        /* 累计久开提醒到点次数（含静音/抢占） */
    uint32_t lockout_events;         /* 累计锁定报警触发次数（每次进入锁定 +1） */
} lock_alert_out_t;

typedef struct
{
    uint8_t inited;
    uint8_t dnd_mode;                /* lock_alert_dnd_t */
    uint32_t open_delay_ms;
    uint32_t open_repeat_ms;

    uint8_t door_known;
    uint8_t door_open;
    uint8_t door_episode;            /* 1=当前处于一次已开始的开门回合 */
    uint8_t long_open_active;        /* 1=已达到久开阈值且未关门 */
    uint8_t long_open_recorded;      /* 1=本次开门已记录久开事件 */
    uint32_t open_since_ms;
    uint32_t next_remind_ms;

    uint8_t lockout_prev;            /* 上一拍 lock_auth 是否 LOCKOUT（边沿检测） */
    uint8_t lockout_active;

    uint8_t beep_owner;              /* lock_alert_beep_owner_t */
    uint32_t beep_start_ms;

    uint32_t long_open_events;
    uint32_t reminder_events;
    uint32_t lockout_events;
} lock_alert_t;

/* 初始化：勿扰默认 AUTO，久开阈值/周期默认 30000 ms，关闭门态与锁定观测。 */
void lock_alert_init(lock_alert_t *a, uint32_t now_ms);

/* 勿扰模式设置/读取；非法枚举值忽略。 */
void lock_alert_set_dnd(lock_alert_t *a, lock_alert_dnd_t mode);
lock_alert_dnd_t lock_alert_get_dnd(const lock_alert_t *a);

/*
 * 久开阈值/重复周期配置（在开门前调用；全程原子生效）：
 *   - 0 表示该项使用默认值 30000 ms。
 *   - 有效上限 LOCK_ALERT_LONG_OPEN_MAX_MS（0x7FFFFFFF，<2^31），保证
 *     ((int32_t)(now - deadline) >= 0) 的回绕比较有效；>= 0x80000000 的值非法。
 *   - 任一项超范围时整次调用被忽略，open_delay_ms/open_repeat_ms 均保持原值，
 *     不会部分生效，也不会在开拍时误触发。
 */
void lock_alert_set_long_open(lock_alert_t *a, uint32_t delay_ms, uint32_t repeat_ms);

/* 勿扰静音判定（纯函数）：AUTO 为 [22:00, 07:00)，时间未知/非法按日间。 */
int lock_alert_dnd_silenced(lock_alert_dnd_t mode, uint8_t time_known,
                            uint8_t hour, uint8_t minute);

/* 每拍推进（建议 10 ms，任务上下文串行调用）；a/in/out 不得为 NULL。 */
void lock_alert_tick(lock_alert_t *a, const lock_alert_in_t *in, lock_alert_out_t *out);

/* 普通反馈（按键/成功音/语音/普通提示）当前是否允许发声。 */
int lock_alert_normal_allowed(const lock_alert_out_t *out, lock_alert_normal_t kind);

#endif /* LOCK_ALERT_H */
