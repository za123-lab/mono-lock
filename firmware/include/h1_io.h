#ifndef H1_IO_H
#define H1_IO_H

/* M2 单件镜像互斥(S06)：M2_ESP 与其它 M2 验证镜像争用 USART1/调度，禁止同时定义。 */
#if defined(M2_ESP) && (defined(M2_RFID) || defined(M2_FINGER) || defined(M2_TTS))
#error "M2_ESP conflicts with M2_RFID/M2_FINGER/M2_TTS: define only one M2 image"
#endif

/* P0 整机集成镜像与任何单件验证镜像互斥：LOCK_INTEG 已内置键盘/指纹/RFID/RGB/霍尔/TTS。 */
#if defined(LOCK_INTEG) && (defined(M2_KEYPAD) || defined(M2_HALL) || defined(M2_RGB) || \
    defined(M2_TTS) || defined(M2_FINGER) || defined(M2_RFID) || defined(M2_ESP))
#error "LOCK_INTEG is the integrated image; do not combine with single-module M2_* macros"
#endif

#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"
#include "rtos_stats.h"

/*
 * H1 第一阶段板级 IO 接口：USART1(PA9/PA10, DMA+IDLE) / 四键(PA0,PE2..PE4) /
 * 蜂鸣器(PF8) / 三阶段时基测量(DWT)。引脚依据 docs/03 板载已核。
 *
 * USART1 两条中断通道（RX 与心跳 TX）：
 *   1) RX 循环 DMA + IDLE：DMA HT/TC 回调与 IDLE 按半圈/全圈/尾部增量分段记账，有新字节才
 *      通知 Uart 任务（不再只靠 NDTR 位置差，整圈不丢）；RX 路径保留。
 *   2) 心跳 TX：Input 任务每 1000ms 把一行 fw_heartbeat 文本交给 BSP（静态 384 字节缓冲，非阻塞）；
 *      HAL_UART_Transmit_DMA 启动 DMA2 Stream7 传输后，DMA 传输完成中断只做“使能 USART TC 中断”，
 *      真正的完成/释放缓冲/通知任务发生在 USART1 TC 中断：USART1_IRQHandler -> HAL_UART_IRQHandler
 *      -> HAL_UART_TxCpltCallback。因此释放缓冲与 hbdone 计数的是 USART1 TC 中断，不是 DMA 传输
 *      完成中断（旧注释中“TX DMA 完成中断唤醒”的表述已更正）。
 * UART/心跳观测计数声明集中在 rtos_stats.h（本头文件包含它）。
 */

/* ---- 四键（低有效）与蜂鸣器 ---- */
extern volatile uint32_t g_key_press[4];          /* KEY0..KEY3 去抖后按下次数 */
extern volatile uint32_t g_beep_on_count;         /* 蜂鸣器开启次数 */

/* ---- 三阶段时基：每 HAL tick 的 CPU 周期数（DWT CYCCNT）---- */
extern volatile uint32_t g_stage1_cpt;            /* HAL_Init 后 */
extern volatile uint32_t g_stage2_cpt;            /* PLL 切换后 */
extern volatile uint32_t g_stage3_cpt;            /* 调度后 HAL tick */
extern volatile uint32_t g_stage3_kcpt;           /* 调度后 内核 tick */

/* Uart 任务句柄：h1_tasks.c 定义；bsp_uart1.c 的 ISR 用它发出任务通知（NULL 检查后使用）。 */
extern TaskHandle_t g_uart_task_handle;

/* BSP 心跳发送结果（BSP 自己负责计数，调用方只按返回值判断是否需要额外动作）。 */
typedef enum
{
    BSP_UART1_TX_ACCEPTED = 0,      /* 已拷入静态缓冲并启动 TX-DMA（g_hb_tx_accepted++） */
    BSP_UART1_TX_SKIPPED_BUSY = 1,  /* 上一帧在途：跳过，不覆盖（g_hb_tx_skipped++） */
    BSP_UART1_TX_FAILED = 2         /* 参数/状态/HAL 失败：未启动（g_hb_tx_failed++） */
} bsp_uart1_tx_result_t;

void bsp_uart1_init(void);
/* 非阻塞发送一帧心跳：data/len 由调用方保证在返回前有效，BSP 会拷入自身静态 DMA 缓冲。 */
bsp_uart1_tx_result_t bsp_uart1_send_heartbeat(const uint8_t *data, uint32_t len);
/* 仅 Uart 任务调用：把 ISR 只置标志的 RX 停收恢复（HAL_UART_Receive_DMA 重装）放到任务上下文。 */
void bsp_uart1_service(void);
/* 仅 Uart 任务调用：xTaskNotifyWait 返回 pdTRUE 后消费 RX/TX 唤醒时延事件（notify_value 为通知值）。 */
void bsp_uart1_consume_wake_events(uint32_t notify_value);
void bsp_uart1_tx_byte(uint8_t b);                /* 轮询发送（外部短接自环调试用）*/
#if defined(M2_TTS) || defined(M2_FINGER) || defined(M2_ESP)
/* 验证构建专用：读取 USART1 RX 收到的新增字节（独立读指针，不改变分段记账）。
 * 仅 M2_TTS / M2_FINGER / M2_ESP 验证构建调用；默认构建不编译该函数。返回实际拷贝字节数。 */
uint32_t bsp_uart1_read_rx(uint8_t *dst, uint32_t cap);
#endif
void bsp_keys_init(void);
uint32_t bsp_keys_read_raw(void);
void bsp_beep_init(void);
void bsp_beep_set(int on);

void clock_probe_init(void);
uint32_t clock_probe_hal_cpt(uint32_t n_ticks);
uint32_t clock_probe_kernel_cpt(uint32_t n_ticks);
#ifdef M0_STAGE_PF9_PROBE
/* 仅测试固件（编译定义 M0_STAGE_PF9_PROBE）：阶段1/2 在 PF9 输出翻转窗口，
 * 由示波器/逻辑分析仪独立测量窗口周期；正常运行构建不编译、不链接这两个函数。 */
void clock_probe_pf9_init(void);
void clock_probe_pf9_window(uint32_t half_ticks, uint32_t edges);
#endif
void bsp_hal_timebase_reset_tick(void);

void h1_start(void);

#endif /* H1_IO_H */
