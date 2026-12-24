#ifndef RTOS_STATS_H
#define RTOS_STATS_H

#include <stdint.h>

/*
 * RTOS 任务/队列/输出 与 USART1 心跳发送的观测计数集中声明（J-Link 探针与串口心跳共用）。
 *
 * 定义位置：
 *   - RTOS 任务/队列/输出（rtos_start.c）：
 *       g_fw_heartbeat, g_lock_cycle, g_health_count, g_hal_tick_snapshot, g_kernel_tick_snapshot,
 *       g_event_sent, g_out_accepted, g_out_applied, g_out_revoked, g_out_dup_ignored,
 *       g_q_sent_ok, g_q_sent_fail, g_q_recv。
 *   - USART1 ISR / 心跳 TX（bsp_uart1.c）：
 *       g_uart_isr_count, g_uart_isr_rx_count, g_uart_isr_tx_count, g_uart_bytes,
 *       g_uart_wake_count, g_uart_timeout_count, g_uart_wake_latency_max, g_uart_isr_tick,
 *       g_loop_tx_count, g_hb_tx_accepted, g_hb_tx_done, g_hb_tx_skipped, g_hb_tx_failed,
 *       g_uart_error_count, g_uart_rx_error_count, g_uart_tx_error_count, g_uart_tx_abort_count,
 *       g_uart_rx_dma_half_count, g_uart_rx_dma_full_count, g_uart_rx_idle_count,
 *       g_uart_rx_recovery_count, g_uart_rx_stale_count, g_uart_rx_invalid_count,
 *       g_uart_notify_merged_count, g_uart_notify_dropped_count,
 *       g_uart_wake_event_rx_count, g_uart_wake_event_tx_count,
 *       g_uart_wake_latency_max_rx, g_uart_wake_latency_max_tx, g_uart_wake_latency_max_ticks。
 *   四键/蜂鸣器/三阶段时基（g_key_press、g_beep_on_count、g_stage*_cpt）声明仍在 h1_io.h，
 *   与板级 IO 接口放在一起；rtos_stats.h 只收 RTOS 与 USART1 观测计数，避免散落 extern。
 *
 * 并发约定（docs/02 §3.2、docs/14）：
 *   - 这些计数均为自然对齐的 32 位 uint32_t；Cortex-M4 上对齐 32 位 load/store 是单次原子
 *     总线访问，不存在“读到一半被改写”的撕裂。每个计数正常情况下只有一个写者（某个任务或
 *     某个 ISR），因此单计数读取无需互斥。
 *   - volatile 只保证每次都真正访问内存（不被编译器缓存进寄存器），它不提供多写者互斥，也不
 *     保证“多个计数一起一致”。需要多计数一致的读取（串口心跳快照）由 h1_tasks.c 在任务临界区
 *     内一次拷贝；USART1/DMA2 的 ISR 优先级为 6，数值上 >= configMAX_SYSCALL_INTERRUPT_PRIORITY
 *     (0x50)，会被 taskENTER_CRITICAL() 的 BASEPRI 屏蔽，因此快照不会被这些 ISR 拆开。
 *   - 例外：g_hb_tx_failed 有任务（BSP 拒绝发送/启动失败、TX 中止完成回调）与 USART1/DMA
 *     错误 ISR（在途 TX DMA 错误）两个写者。任务侧所有读-改-写都用 taskENTER_CRITICAL() 包裹，
 *     它屏蔽优先级数值 >= configMAX_SYSCALL_INTERRUPT_PRIORITY 的中断（USART1/DMA2 为 6），
 *     因此 ISR 不会在任务读-改-写中间插入。s_tx_busy 表示一帧占用发送缓冲（任务启动 DMA
 *     到 TC 完成/错误/中止结束）；ISR 只在 s_tx_busy==1 的在途帧路径计数，任务的
 *     “启动 DMA + 接受计数 + 置 s_tx_busy”在同一个临界区内完成，见 bsp_uart1.c。
 *     新增 RX 分段/回调计数由同一优先级（6）的 USART1/DMA2 ISR 串行写；g_uart_notify_dropped_count
 *     在 ISR 与任务消费临界区都会刷新，消费侧的读-改-写受任务临界区屏蔽，不会与 ISR 交错。
 *   - ISR 内只做计数、清标志、FromISR 通知，不打印、不解析、不阻塞、不调用 HAL 阻塞 API。
 *   - 计数按 2^32 回绕；观测时应比较增量，不能把绝对值当作永不回绕。
 */

/* ---- RTOS 任务/队列/输出（rtos_start.c 定义）---- */
extern volatile uint32_t g_fw_heartbeat;       /* Lock 任务循环心跳 */
extern volatile uint32_t g_lock_cycle;         /* Lock 任务成功处理的锁周期 */
extern volatile uint32_t g_health_count;       /* Health 任务循环次数 */
extern volatile uint32_t g_hal_tick_snapshot;  /* Health 任务采样的 HAL_GetTick() */
extern volatile uint32_t g_kernel_tick_snapshot; /* Health 任务采样的 xTaskGetTickCount() */
extern volatile uint32_t g_event_sent;         /* 事件队列成功发送次数 */
extern volatile uint32_t g_out_accepted;       /* 输出被接受次数 */
extern volatile uint32_t g_out_applied;        /* 输出落地次数 */
extern volatile uint32_t g_out_revoked;        /* 输出撤销次数 */
extern volatile uint32_t g_out_dup_ignored;    /* 输出重复忽略次数 */
extern volatile uint32_t g_q_sent_ok;          /* 队列发送成功次数 */
extern volatile uint32_t g_q_sent_fail;        /* 队列发送失败次数 */
extern volatile uint32_t g_q_recv;             /* 队列接收次数 */

/* ---- USART1 / DMA / 心跳发送（bsp_uart1.c 定义）---- */
extern volatile uint32_t g_uart_isr_count;        /* USART1 有效中断总数 = RX-IDLE 有新字节 + TX 完成 */
extern volatile uint32_t g_uart_isr_rx_count;     /* RX-IDLE 且累计有待通知字节的次数（含整圈由 DMA 回调记账） */
extern volatile uint32_t g_uart_isr_tx_count;     /* 心跳帧发送完成次数（USART1 TC 中断中的 HAL 回调） */
extern volatile uint32_t g_uart_bytes;            /* RX 累计字节（DMA 半圈/全圈与 IDLE 尾段之和） */
extern volatile uint32_t g_uart_wake_count;       /* Uart 任务被中断通知唤醒次数 */
extern volatile uint32_t g_uart_timeout_count;    /* Uart 任务等待通知超时次数（无数据） */
extern volatile uint32_t g_uart_wake_latency_max; /* ISR 通知到任务运行最大时延（DWT 周期，不是 tick） */
extern volatile uint32_t g_uart_isr_tick;         /* 最近一次 USART1 通知时的内核 tick（兼容观测，不再用于时延） */

extern volatile uint32_t g_uart_rx_dma_half_count; /* RX 循环 DMA 半传输回调次数（32 字节边界） */
extern volatile uint32_t g_uart_rx_dma_full_count; /* RX 循环 DMA 全传输回调次数（整圈 64 字节边界） */
extern volatile uint32_t g_uart_rx_idle_count;     /* RX IDLE 标志处理次数（含无新字节的空闲） */
extern volatile uint32_t g_uart_rx_recovery_count; /* RX 流重新启动成功次数（错误/中止恢复） */
extern volatile uint32_t g_uart_rx_stale_count;    /* 迟到且已被 IDLE 覆盖的 RX 半传输事件次数 */
extern volatile uint32_t g_uart_rx_invalid_count;  /* RX 记账参数/位置非法次数 */
extern volatile uint32_t g_uart_notify_merged_count; /* 同一次唤醒合并的多余通知数（ulValue-1 累加） */
extern volatile uint32_t g_uart_notify_dropped_count; /* 唤醒时延环形队列满而丢弃的事件数 */
extern volatile uint32_t g_uart_wake_event_rx_count;  /* 已消费的 RX 通知时延事件数 */
extern volatile uint32_t g_uart_wake_event_tx_count;  /* 已消费的 TX 通知时延事件数 */
extern volatile uint32_t g_uart_wake_latency_max_rx;  /* RX 通知到任务运行最大时延（DWT 周期） */
extern volatile uint32_t g_uart_wake_latency_max_tx;  /* TX 通知到任务运行最大时延（DWT 周期） */
extern volatile uint32_t g_uart_wake_latency_max_ticks; /* 通知到任务运行最大时延（内核 tick，分辨率 1ms） */

extern volatile uint32_t g_loop_tx_count;         /* 兼容旧探针：BSP 已接受并启动 TX-DMA 的次数（= g_hb_tx_accepted） */
extern volatile uint32_t g_hb_tx_accepted;        /* 心跳帧被 BSP 接受并启动 TX-DMA */
extern volatile uint32_t g_hb_tx_done;            /* 心跳帧 TX 完成（USART1 TC 中断） */
extern volatile uint32_t g_hb_tx_skipped;         /* 上一帧未完成，本帧跳过（不覆盖在途缓冲） */
extern volatile uint32_t g_hb_tx_failed;          /* 参数/状态/HAL 启动失败、在途 TX DMA 错误，或被中止的在途帧 */

extern volatile uint32_t g_uart_error_count;      /* HAL_UART_ErrorCallback 总次数 */
extern volatile uint32_t g_uart_rx_error_count;   /* 接收侧错误（ORE/FE/NE/PE 或 RX DMA 错误） */
extern volatile uint32_t g_uart_tx_error_count;   /* 在途发送帧的 TX DMA 错误 */
extern volatile uint32_t g_uart_tx_abort_count;   /* 连续忙跳过达到阈值后发出的 TX 中止请求次数 */

#endif /* RTOS_STATS_H */
