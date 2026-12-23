#ifndef LOCK_WAIT_H
#define LOCK_WAIT_H

#include <stdint.h>

/*
 * 阻塞等待的剩余时间计算（纯 C，无 HAL、无 RTOS）。
 *
 * 修复 docs/05「RT1 修复后独立复验」指出的等待边界下溢：若分两次读 tick，
 * 首次读到 deadline-1、第二次读到 deadline+1，则无符号 (deadline-now) 会下溢成
 * 0xFFFFFFFF，导致长时间等待。此处用有符号差值同时判断“是否到期”和“剩余量”，
 * 已到期直接返回 0（不等待），并对剩余量做上限裁剪（健康期限）。
 */

/* 已到点（now 到达或越过 deadline）返回 1；32 位回绕安全。 */
int lock_wait_expired(uint32_t now, uint32_t deadline);

/* 返回应阻塞的 tick 数：已到期返回 0；否则 min(剩余, max_wait)。回绕安全。 */
uint32_t lock_wait_ticks(uint32_t now, uint32_t deadline, uint32_t max_wait);

#endif /* LOCK_WAIT_H */
