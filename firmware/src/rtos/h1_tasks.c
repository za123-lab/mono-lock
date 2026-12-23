/*
 * H1 第一阶段任务：USART1 唤醒/超时任务、四键扫描+蜂鸣器+任务心跳任务。
 *
 * Uart 任务：每轮先调用 bsp_uart1_service() 在任务上下文处理 RX 停收恢复；再限时(300ms)等待
 *             USART1(心跳 TC 完成 / RX IDLE)中断通知，统计唤醒次数与最大时延；无通知则计超时
 *             （保留超时对照）。
 * Input 任务：每 10ms 采样四键消抖（稳定 20ms），按下计次并短鸣 30ms（beep_timer 分离
 *             active 与 deadline，截止值允许为 0 或回绕）；每 1000ms 在任务临界区一次拷贝
 *             21 个观测计数为快照，格式化为一行 fw_heartbeat 文本后交给 BSP 非阻塞发送。
 *             上一帧未完成时 BSP 跳过本帧，不覆盖在途缓冲。
 */
#include "FreeRTOS.h"
#include "task.h"
#include "h1_io.h"
#include "beep_timer.h"
#include "fw_heartbeat.h"

TaskHandle_t g_uart_task_handle = NULL;

static StaticTask_t s_uart_tcb;
static StaticTask_t s_input_tcb;
static StackType_t  s_uart_stack[512];
static StackType_t  s_input_stack[384];

/* 心跳文本缓冲（仅 Input 任务使用；BSP 接收后拷入自己的 DMA 缓冲，返回前有效即可）。 */
static char s_hb_line[FW_HEARTBEAT_LINE_MAX];

extern void vAssertCalled(const char *pcFile, unsigned long ulLine);

static void uart_task(void *arg);
static void input_task(void *arg);

void h1_start(void)
{
    g_uart_task_handle = xTaskCreateStatic(uart_task, "Uart", 512, NULL, 5,
                                           s_uart_stack, &s_uart_tcb);
    (void)xTaskCreateStatic(input_task, "Input", 384, NULL, 3,
                            s_input_stack, &s_input_tcb);
    if (g_uart_task_handle == NULL)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
}

static void uart_task(void *arg)
{
    uint32_t ulValue;

    (void)arg;

    for (;;)
    {
        /* ISR 只置 s_rx_restart_pending；重新 HAL_UART_Receive_DMA 必须在这里做。 */
        bsp_uart1_service();

        if (xTaskNotifyWait(0U, 0xFFFFFFFFU, &ulValue, pdMS_TO_TICKS(300)) == pdTRUE)
        {
            uint32_t now = (uint32_t)xTaskGetTickCount();
            uint32_t lat = now - g_uart_isr_tick;

            g_uart_wake_count++;
            if (lat > g_uart_wake_latency_max)
            {
                g_uart_wake_latency_max = lat;
            }
        }
        else
        {
            g_uart_timeout_count++;
        }
    }
}

static void input_task(void *arg)
{
    TickType_t last = xTaskGetTickCount();
    uint32_t raw_prev = 0U;
    uint32_t stable_cnt = 0U;
    uint32_t key_state = 0U;
    uint32_t loopn = 0U;
    TickType_t now;
    beep_timer_t beep;
    fw_heartbeat_snapshot_t snap;

    (void)arg;
    beep_timer_init(&beep);

    for (;;)
    {
        uint32_t raw;
        uint32_t k;

        vTaskDelayUntil(&last, pdMS_TO_TICKS(10));
        now = xTaskGetTickCount();

        /* 键盘消抖：连续 2 次（20ms）相同才确认为新状态。 */
        raw = bsp_keys_read_raw();
        if (raw == raw_prev)
        {
            if (stable_cnt < 3U)
            {
                stable_cnt++;
            }
        }
        else
        {
            stable_cnt = 0U;
            raw_prev = raw;
        }

        if ((stable_cnt >= 2U) && (raw != key_state))
        {
            for (k = 0U; k < 4U; k++)
            {
                uint32_t bit = (1U << k);
                if (((raw & bit) != 0U) && ((key_state & bit) == 0U))
                {
                    g_key_press[k]++;
                    bsp_beep_set(1);
                    /* 重复按键重新计时：deadline = now + 30，允许回绕到 0。 */
                    beep_timer_start(&beep, (uint32_t)now, (uint32_t)pdMS_TO_TICKS(30));
                }
            }
            key_state = raw;
        }

        /* 到期先关输出，再清激活标志；deadline==0 也是合法截止值（旧哨兵缺陷）。 */
        if (beep_timer_expired(&beep, (uint32_t)now) != 0)
        {
            bsp_beep_set(0);
            beep_timer_clear(&beep);
        }

        /* 每 1000ms 发送一行非阻塞心跳；发送完成中断唤醒 Uart 任务。 */
        if ((loopn % 100U) == 0U)
        {
            size_t len;

            /* 一次临界区拷贝 21 个计数，避免同一行里 hal/kern 与各计数来自不同时刻。 */
            taskENTER_CRITICAL();
            snap.hal = g_hal_tick_snapshot;
            snap.kern = g_kernel_tick_snapshot;
            snap.lock = g_lock_cycle;
            snap.fw = g_fw_heartbeat;
            snap.health = g_health_count;
            snap.qok = g_q_sent_ok;
            snap.qfail = g_q_sent_fail;
            snap.qrecv = g_q_recv;
            snap.oacc = g_out_accepted;
            snap.oapp = g_out_applied;
            snap.orev = g_out_revoked;
            snap.odup = g_out_dup_ignored;
            snap.uwake = g_uart_wake_count;
            snap.utmo = g_uart_timeout_count;
            snap.isrrx = g_uart_isr_rx_count;
            snap.isrtx = g_uart_isr_tx_count;
            snap.hbok = g_hb_tx_accepted;
            snap.hbdone = g_hb_tx_done;
            snap.hbskip = g_hb_tx_skipped;
            snap.hbfail = g_hb_tx_failed;
            snap.latmax = g_uart_wake_latency_max;
            taskEXIT_CRITICAL();

            len = fw_heartbeat_format(s_hb_line, sizeof(s_hb_line), &snap);
            /* 最坏 351 字节 < 384（fw_heartbeat.c 编译期断言）：截断/非法时不发送。 */
            if ((len > 0U) && (len < sizeof(s_hb_line)))
            {
                (void)bsp_uart1_send_heartbeat((const uint8_t *)s_hb_line, (uint32_t)len);
            }
        }
        loopn++;
    }
}
