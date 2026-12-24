#ifndef UART_RX_ACCOUNT_H
#define UART_RX_ACCOUNT_H

#include <stdint.h>

/*
 * USART1 RX 循环 DMA 分段记账（纯 C，主机可测）。
 *
 * DMA 写位置只在 [0, buf_size) 内循环，单看 NDTR 差值无法区分“整圈/多圈”。
 * 本模块要求 BSP 按时间顺序提交三类事件：
 *   - HALF：DMA 半传输回调（位置 buf_size/2）；
 *   - FULL：DMA 全传输回调（位置 0，表示一圈结束）；
 *   - IDLE：USART IDLE，提交当前 NDTR 位置（可为任意位置）。
 * 每次只累计自上一次已记账位置以来的正向增量；同一位置上的边界事件表示
 * 已走完整圈（buf_size），而同一位置上的 IDLE 表示没有新字节。
 * BSP 在 IDLE 记账前须先处理挂起的 DMA 半/全传输中断，保证事件时间顺序。
 */

typedef enum
{
    UART_RX_SEG_IDLE = 0,
    UART_RX_SEG_HALF = 1,
    UART_RX_SEG_FULL = 2
} uart_rx_seg_t;

typedef struct
{
    uint32_t bytes;    /* 本次事件新增记账字节 */
    uint32_t stale;    /* 1 = 迟到的半传输回调已覆盖，未重复记账 */
    uint32_t invalid;  /* 1 = 参数/位置非法，未改状态 */
} uart_rx_account_delta_t;

typedef struct
{
    uint16_t buf_size;
    uint16_t last_pos;
    uint32_t bytes;
    uint32_t idle_events;
    uint32_t half_events;
    uint32_t full_events;
    uint32_t stale_events;
    uint32_t invalid_events;
} uart_rx_account_t;

/* 返回 1 表示初始化成功；buf_size 须为 >=4 的偶数。 */
int uart_rx_account_init(uart_rx_account_t *st, uint16_t buf_size);

/* 提交一个 RX 分段事件；返回本次新增/忽略原因。st 为 NULL 时 delta.invalid=1。 */
uart_rx_account_delta_t uart_rx_account_push(uart_rx_account_t *st,
                                             uart_rx_seg_t seg,
                                             uint16_t pos);

#endif /* UART_RX_ACCOUNT_H */
