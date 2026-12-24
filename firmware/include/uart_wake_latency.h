#ifndef UART_WAKE_LATENCY_H
#define UART_WAKE_LATENCY_H

#include <stdint.h>

/*
 * USART1 通知→Uart 任务运行 时延记录（纯 C，主机可测）。
 *
 * ISR 用 uart_wake_latency_record() 记录每个通知事件（来源 RX/TX、DWT 周期、
 * 内核 tick）；任务用 uart_wake_latency_consume() 一次消费全部待处理事件。
 * 记录用哑铃（单生产者串行）由 BSP 的临界区/同优先级中断保证，不阻塞。
 * 容量满时丢弃最新事件并累计 dropped，不覆盖未消费旧事件。
 */

#define UART_WAKE_SOURCE_RX 0U
#define UART_WAKE_SOURCE_TX 1U
#define UART_WAKE_EVENT_CAP 16U
/* 最近若干次已消费事件的分来源时延样本（环形，单位 DWT 周期），用于逐次配对取证。 */
#define UART_WAKE_LATENCY_SAMPLES 8U

typedef struct
{
    uint32_t cycle;
    uint32_t tick;
    uint8_t source;
} uart_wake_event_t;

typedef struct
{
    uart_wake_event_t events[UART_WAKE_EVENT_CAP];
    uint8_t head;
    uint8_t count;
    uint32_t recorded;
    uint32_t consumed;
    uint32_t dropped;
    uint32_t rx_events;
    uint32_t tx_events;
    uint32_t max_cycles;
    uint32_t max_rx_cycles;
    uint32_t max_tx_cycles;
    uint32_t max_ticks;
    uint32_t max_rx_ticks;
    uint32_t max_tx_ticks;
    uint32_t last_rx_cycles[UART_WAKE_LATENCY_SAMPLES];
    uint32_t last_tx_cycles[UART_WAKE_LATENCY_SAMPLES];
    uint8_t last_rx_pos;
    uint8_t last_tx_pos;
} uart_wake_latency_t;

void uart_wake_latency_init(uart_wake_latency_t *st);

/* 返回 1=已入队，0=参数非法/队列满（dropped++）。 */
int uart_wake_latency_record(uart_wake_latency_t *st,
                             uint32_t cycle,
                             uint32_t tick,
                             uint8_t source);

/*
 * 消费所有已记录事件，用同一 now_cycle/now_tick 计算无符号回绕安全的时延。
 * rx_count/tx_count 可为 NULL；返回消费的事件总数。
 */
uint32_t uart_wake_latency_consume(uart_wake_latency_t *st,
                                   uint32_t now_cycle,
                                   uint32_t now_tick,
                                   uint32_t *rx_count,
                                   uint32_t *tx_count);

#endif /* UART_WAKE_LATENCY_H */
