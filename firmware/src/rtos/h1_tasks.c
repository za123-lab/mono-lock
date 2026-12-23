/*
 * H1 第一阶段任务：USART1 唤醒/超时任务、四键扫描+蜂鸣器+唤醒触发任务。
 *
 * Uart 任务：限时(300ms)等待 USART1(TX-DMA 完成 / RX IDLE)中断通知，统计唤醒次数与最大时延；
 *             无数据则计超时（超时对照）。
 * Input 任务：每 10ms 采样四键消抖（稳定 20ms），按下计次并短鸣 30ms；
 *             每 1000ms 触发一次 USART1 TX-DMA，完成中断唤醒 Uart 任务（无需外部短接）。
 */
#include "FreeRTOS.h"
#include "task.h"
#include "h1_io.h"

TaskHandle_t g_uart_task_handle = NULL;

static StaticTask_t s_uart_tcb;
static StaticTask_t s_input_tcb;
static StackType_t  s_uart_stack[512];
static StackType_t  s_input_stack[384];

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
    TickType_t beep_until = 0;
    TickType_t now;

    (void)arg;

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
                    beep_until = now + pdMS_TO_TICKS(30);
                }
            }
            key_state = raw;
        }

        if ((beep_until != 0) && ((int32_t)(now - beep_until) >= 0))
        {
            bsp_beep_set(0);
            beep_until = 0;
        }

        /* 每 1000ms 触发一次 USART1 TX-DMA；完成中断唤醒 Uart 任务。 */
        if ((loopn % 100U) == 0U)
        {
            bsp_uart1_start_txdma_wake();
        }
        loopn++;
    }
}
