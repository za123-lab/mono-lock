#ifndef LOCK_DEADLINE_H
#define LOCK_DEADLINE_H

#include <stdint.h>

/*
 * 纯 C 期限计算工具（无 HAL、无 RTOS、无动态分配）。
 * 面向 docs/11 §2.4 与 T02/T19：32 位毫秒单调计数的回绕安全期限判断，
 * 以及毫秒到 tick 的向上取整换算。可在主机直接单元测试（firmware/test/host）。
 */

/* 到点（now 已到达或越过 deadline）返回 1，否则返回 0；使用无符号差值处理回绕。 */
int lock_deadline_expired(uint32_t now_ms, uint32_t deadline_ms);

/* 毫秒换算 tick 数，向上取整，避免短等待被舍入为 0 造成忙轮询（docs/14 §2.1）。 */
uint32_t lock_ms_to_ticks(uint32_t ms, uint32_t tick_hz);

#endif /* LOCK_DEADLINE_H */
