#ifndef H1_IO_H
#define H1_IO_H

#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"

/*
 * H1 第一阶段板级 IO 接口：USART1(PA9/PA10, DMA+IDLE) / 四键(PA0,PE2..PE4) /
 * 蜂鸣器(PF8) / 三阶段时基测量(DWT)。引脚依据 docs/03 板载已核。
 * USART1 提供两条中断：RX 循环 DMA + IDLE；TX DMA 完成中断（不依赖外部短接，用于唤醒取证）。
 */

/* ---- USART1 / DMA / IDLE 统计 ---- */
extern volatile uint32_t g_uart_isr_count;        /* USART1 中断次数（RX-IDLE 或 TX-DMA 完成）*/
extern volatile uint32_t g_uart_bytes;            /* RX 累计字节 */
extern volatile uint32_t g_uart_wake_count;       /* 任务被中断唤醒次数 */
extern volatile uint32_t g_uart_timeout_count;    /* 等待超时次数（无数据） */
extern volatile uint32_t g_uart_wake_latency_max; /* ISR 通知到任务运行 最大时延(tick) */
extern volatile uint32_t g_uart_isr_tick;         /* ISR 通知时的内核 tick */
extern volatile uint32_t g_loop_tx_count;         /* TX-DMA 触发次数 */

/* ---- 四键（低有效）与蜂鸣器 ---- */
extern volatile uint32_t g_key_press[4];          /* KEY0..KEY3 去抖后按下次数 */
extern volatile uint32_t g_beep_on_count;         /* 蜂鸣器开启次数 */

/* ---- 三阶段时基：每 HAL tick 的 CPU 周期数（DWT CYCCNT）---- */
extern volatile uint32_t g_stage1_cpt;            /* HAL_Init 后 */
extern volatile uint32_t g_stage2_cpt;            /* PLL 切换后 */
extern volatile uint32_t g_stage3_cpt;            /* 调度后 HAL tick */
extern volatile uint32_t g_stage3_kcpt;           /* 调度后 内核 tick */

void bsp_uart1_init(void);
void bsp_uart1_start_txdma_wake(void);            /* 触发 TX-DMA，完成中断唤醒任务 */
void bsp_uart1_tx_byte(uint8_t b);                /* 轮询发送（外部短接自环调试用）*/
void bsp_keys_init(void);
uint32_t bsp_keys_read_raw(void);
void bsp_beep_init(void);
void bsp_beep_set(int on);

void clock_probe_init(void);
uint32_t clock_probe_hal_cpt(uint32_t n_ticks);
uint32_t clock_probe_kernel_cpt(uint32_t n_ticks);

void h1_start(void);

#endif /* H1_IO_H */
