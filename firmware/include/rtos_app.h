#ifndef RTOS_APP_H
#define RTOS_APP_H

#include <stdint.h>

/*
 * RT1 最小 FreeRTOS 系统对外接口。
 * 当前只运行 Lock / Health / 合成事件源三个静态任务，输出接板载双灯（回归）。
 * 业务状态机 lock_step、存储与联网在后续 FW1/FW2/N1 接入，本层先保留等待点与回归项。
 */

typedef struct
{
    uint32_t id;    /* 事件序号 */
    uint32_t kind;  /* 事件类别（最小系统固定为 1） */
} app_event_t;

/* ---- 供 J-Link / 调试器观测的全局（非 static，可在 map/ELF 中定位）---- */
extern volatile uint32_t g_fw_heartbeat;        /* Lock 任务每轮步进计数 */
extern volatile uint32_t g_lock_cycle;          /* 模拟输出生效（点亮 LED1）次数 */
extern volatile uint32_t g_health_count;        /* Health 任务 100ms 采样计数 */
extern volatile uint32_t g_hal_tick_snapshot;   /* 最近一次 HAL_GetTick()（TIM6 时基）*/
extern volatile uint32_t g_kernel_tick_snapshot;/* 最近一次 xTaskGetTickCount()（内核 tick）*/
extern volatile uint32_t g_event_sent;          /* 合成请求尝试次数 */
extern volatile uint32_t g_out_accepted;        /* 空闲态接受并进入输出的请求数 */
extern volatile uint32_t g_out_applied;         /* 实际点亮模拟输出次数 */
extern volatile uint32_t g_out_revoked;         /* 5s 到期撤销输出次数 */
extern volatile uint32_t g_out_dup_ignored;     /* 输出活动期间的重复请求（忽略、不续期）*/
extern volatile uint32_t g_q_sent_ok;           /* 入队成功次数 */
extern volatile uint32_t g_q_sent_fail;         /* 入队失败（满）次数 */
extern volatile uint32_t g_q_recv;              /* 出队（被消费者处理）次数 */
extern volatile uint32_t g_stack_overflow_count;/* 栈溢出钩子触发次数 */
extern volatile uint32_t g_assert_count;        /* 断言触发次数 */

/* ---- 板级 LED（PF9/PF10，低电平点亮）---- */
void board_leds_init(void);
void board_leds_off(void);
void board_led_set(int led_index, int on);

/* ---- 创建静态任务/队列并启动调度器；正常情况下不返回 ---- */
void rtos_app_start(void);

/* 集成镜像（LOCK_INTEG）用：外部触发一次模拟开锁（推入输入队列并唤醒 Lock 任务）。
 * 默认构建不定义该函数（仅被 lock_integ 调用）。返回 1=入队成功，0=队列满/未就绪。 */
int rtos_app_notify_unlock(uint32_t src);

#endif /* RTOS_APP_H */
