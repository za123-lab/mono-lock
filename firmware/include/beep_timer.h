#ifndef BEEP_TIMER_H
#define BEEP_TIMER_H

#include <stdint.h>

/*
 * 蜂鸣器截止计时（纯 C，无 HAL / RTOS / 动态分配；主机可直接单元测试）。
 *
 * 旧实现（docs/16 A2、docs/17 P0-1）把 TickType_t==0 兼作“未激活”哨兵：
 *     if ((beep_until != 0) && ((int32_t)(now - beep_until) >= 0)) { 关闭; beep_until = 0; }
 * 当 30ms 截止值恰好在 32 位 tick 回绕时等于 0，关闭判断会永远跳过。
 *
 * 这里把 active 与 deadline 分离：deadline 允许为任意值（包括 0），是否计时只看 active；
 * 到期比较复用 lock_deadline_expired() 的无符号差值语义（|now-deadline| < 2^31 时回绕安全）。
 *
 * 语义：
 *   - init(): deadline=0，active=0（未激活、永不到期）。
 *   - start(t, now, duration): active=1，deadline = now + duration（uint32 回绕）。
 *     重复 start 会重新计时（覆盖原 deadline），从本次 now 起算。
 *   - is_active(t): 返回 active。到期后、clear 前仍为 1，调用方应先关蜂鸣器再 clear。
 *   - expired(t, now): 仅当 active 且 lock_deadline_expired(now, deadline) 为真时返回 1；
 *     只判断，不修改状态。
 *   - clear(t): active=0；之后无论 now 为何值 expired() 恒为 0。
 *
 * 调用约定：任务上下文串行调用；时间基准由调用方传入（目标板为内核 tick，主机测试为假时钟）。
 */

typedef struct
{
    uint32_t deadline;
    uint8_t active;
} beep_timer_t;

void beep_timer_init(beep_timer_t *t);
void beep_timer_start(beep_timer_t *t, uint32_t now, uint32_t duration);
int beep_timer_is_active(const beep_timer_t *t);
int beep_timer_expired(const beep_timer_t *t, uint32_t now);
void beep_timer_clear(beep_timer_t *t);

#endif /* BEEP_TIMER_H */
