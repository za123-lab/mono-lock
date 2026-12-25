#ifndef LOCK_AUTH_H
#define LOCK_AUTH_H

#include <stdint.h>

/*
 * 统一认证与开锁状态机（纯 C，无 HAL / RTOS / 动态分配，主机可直接单测）。
 *
 * 依据 docs/01 §3.1 F1~F4 与 docs/04 §4.1：
 *   - 认证成功：进入 UNLOCKED，保持 5 s 后自动回待机（回锁）；解锁窗口内再次成功不续期。
 *   - 认证失败：连续失败累计；达 5 次进入 LOCKOUT 持续 60 s；否则 DENIED 2 s 后回待机。
 *   - LOCKOUT 期间拒绝一切尝试，不动作；LOCKOUT 期满清空失败计数。
 *
 * 本模块只做裁决与计时，不碰硬件：模拟输出（板载 LED1）由上层在 lock_auth_attempt 返回 1 时
 * 通过 RTOS 队列通知 Lock 任务点亮；RGB / 蜂鸣器 / 语音由上层按状态与迁移驱动。
 * 时间由调用方注入 now_ms（uint32 毫秒，回绕安全：仅在 |now-deadline| < 2^31 有意义）。
 * 调用约定：单任务上下文串行调用。
 */

#define LOCK_AUTH_UNLOCK_HOLD_MS 5000u  /* 开锁模拟窗口 5 s（docs/04 §4.1） */
#define LOCK_AUTH_DENY_HOLD_MS   2000u  /* 拒绝后 2 s 回待机（docs/04 §4.1） */
#define LOCK_AUTH_LOCKOUT_MS     60000u /* 连续失败锁定 60 s（docs/01 F4） */
#define LOCK_AUTH_MAX_FAILS      5u     /* 连续失败阈值 */

typedef enum
{
    LOCK_AUTH_STATE_IDLE = 0,   /* 待机 */
    LOCK_AUTH_STATE_UNLOCKED = 1, /* 已开锁（5 s 窗口） */
    LOCK_AUTH_STATE_DENIED = 2,   /* 单次拒绝（2 s 反馈） */
    LOCK_AUTH_STATE_LOCKOUT = 3   /* 连续失败锁定（60 s） */
} lock_auth_state_t;

typedef enum
{
    LOCK_AUTH_METHOD_PIN = 1,    /* 矩阵键盘密码 */
    LOCK_AUTH_METHOD_FINGER = 2, /* 指纹 */
    LOCK_AUTH_METHOD_CARD = 3    /* RFID 卡 */
} lock_auth_method_t;

typedef struct
{
    uint8_t  state;          /* lock_auth_state_t */
    uint8_t  fail_count;     /* 连续失败次数（0..5） */
    uint32_t deadline_ms;    /* 当前状态截止时刻（UNLOCKED/DENIED/LOCKOUT） */
    uint32_t unlock_count;   /* 成功触发开锁次数（诊断） */
    uint32_t deny_count;     /* 拒绝次数（诊断） */
    uint32_t lockout_count;  /* 进入锁定次数（诊断） */
} lock_auth_t;

void lock_auth_init(lock_auth_t *a, uint32_t now_ms);

/*
 * 提交一次认证结果。credential_ok 非 0 表示凭据正确。
 * 返回 1 = 本次应执行一次开锁动作（上层据此通知 Lock 任务点亮模拟输出）；
 * 返回 0 = 不动作（失败 / 锁定期拒绝 / 解锁窗口内重复成功不续期）。
 */
int lock_auth_attempt(lock_auth_t *a, lock_auth_method_t method,
                      int credential_ok, uint32_t now_ms);

/* 时间推进：处理 5 s 回锁 / 2 s 拒绝回待机 / 60 s 锁定到期。返回 1=本 tick 状态发生变化。 */
int lock_auth_tick(lock_auth_t *a, uint32_t now_ms);

lock_auth_state_t lock_auth_state(const lock_auth_t *a);
uint8_t lock_auth_fail_count(const lock_auth_t *a);
int lock_auth_is_locked_out(const lock_auth_t *a);

#endif /* LOCK_AUTH_H */
