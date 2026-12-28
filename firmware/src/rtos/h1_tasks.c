/*
 * H1 第一阶段任务：USART1 唤醒/超时任务、四键扫描+蜂鸣器+任务心跳任务。
 *
 * Uart 任务：每轮先调用 bsp_uart1_service() 在任务上下文处理 RX 停收恢复；再限时(300ms)等待
 *             USART1(心跳 TC 完成 / RX DMA 半圈·全圈·IDLE)中断通知，唤醒后消费 RX/TX 分离的
 *             DWT 周期时延事件并统计合并通知数；无通知则计超时（保留超时对照）。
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

/* Input 任务栈字数：M2_ESP 的 join→cwjap→escape 路径更深，单独增大以留足 25% 余量(S02)；
 * 数组长度与 xTaskCreateStatic 深度共用同一常量，避免两处漂移。 */
#if defined(M2_ESP) || defined(LOCK_INTEG)
#define H1_INPUT_STACK_WORDS 512u
#else
#define H1_INPUT_STACK_WORDS 384u
#endif

static StackType_t  s_input_stack[H1_INPUT_STACK_WORDS];

/* 心跳文本缓冲（仅 Input 任务使用；BSP 接收后拷入自己的 DMA 缓冲，返回前有效即可）。 */
static char s_hb_line[FW_HEARTBEAT_LINE_MAX];

extern void vAssertCalled(const char *pcFile, unsigned long ulLine);

static void uart_task(void *arg);
static void input_task(void *arg);

void h1_start(void)
{
    g_uart_task_handle = xTaskCreateStatic(uart_task, "Uart", 512, NULL, 5,
                                           s_uart_stack, &s_uart_tcb);
    (void)xTaskCreateStatic(input_task, "Input", H1_INPUT_STACK_WORDS, NULL, 3,
                            s_input_stack, &s_input_tcb);
    if (g_uart_task_handle == NULL)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
#ifdef LOCK_INTEG
    {
        /* 集成构建：创建管理请求/完成静态队列（网络任务 → Input 任务串行投递）。
         * 放在既有 __LINE__ 断言之后，避免改变默认构建断言常量（零回归）。 */
        extern int rtos_admin_start(void);
        if (rtos_admin_start() != 0)
        {
            vAssertCalled(__FILE__, __LINE__);
        }
        /* 第 42 轮：独立 Net 任务（USART3/ESP 桥接 + TLS 1.3 + v6），
         * 在既有断言之后启动，不改变本文件既有 __LINE__ 常量。 */
        {
            extern int rtos_net_start(void);
            if (rtos_net_start() != 0)
            {
                vAssertCalled(__FILE__, __LINE__);
            }
        }
    }
#endif
}

/*
 * M1 自检构建（-ExtraDefines M1_SELFTEST）专用包含与缓冲放在 h1_start 之后，
 * 不改变其行号：默认构建的 __LINE__ 断言常量与 M0 基线 HEX 保持一致。
 */
#ifdef M1_SELFTEST
#include "stm32f4xx_hal.h"
#include "m1_selftest.h"
#include "m1_report.h"

/* M1 自检报告行缓冲（仅自检构建；同样由 BSP 拷入静态 DMA 缓冲）。 */
static char s_m1_line[M1_REPORT_LINE_MAX];
static char s_w_line[M1_WTEST_LINE_MAX];
static char s_a_line[M1_EEPA_LINE_MAX];
#endif

#ifdef M2_KEYPAD
#include "m2_keypad.h"
#endif

#ifdef M2_HALL
#include "m2_hall.h"
#endif

#ifdef M2_RGB
#include "m2_rgb.h"
#endif

#ifdef M2_TTS
#include "m2_tts.h"
#endif

#ifdef M2_FINGER
#include "m2_finger.h"
#endif

#ifdef M2_RFID
#include "m2_rfid.h"
#endif

#ifdef M2_ESP
#include "m2_esp.h"
#endif

#ifdef LOCK_INTEG
#include "lock_integ.h"
#include "rtos_admin.h"
#endif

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
            g_uart_wake_count++;
            bsp_uart1_consume_wake_events(ulValue);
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
#ifdef LOCK_INTEG
    /* 集成镜像：四键消抖与默认蜂鸣由 lock_integ 独占；此处仅消除未用变量/参数告警，默认构建此块不编译。 */
    (void)raw_prev;
    (void)stable_cnt;
    (void)key_state;
    (void)beep;
#endif

    for (;;)
    {
#ifndef LOCK_INTEG
        uint32_t raw;
        uint32_t k;
#endif

        vTaskDelayUntil(&last, pdMS_TO_TICKS(10));
        now = xTaskGetTickCount();

#ifndef LOCK_INTEG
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
#endif /* !LOCK_INTEG */

#ifdef M1_SELFTEST
        /*
         * M1 自检构建（-ExtraDefines M1_SELFTEST）：
         *   loopn==50（启动约 0.5 s）执行一次性探测：24C02 0x50 / W25Q128 JEDEC / LSE-RTC；
         *   此后每 5 s（loopn = 250, 750, ...）刷新 RTC 并输出一行 "M1 ..." 诊断文本。
         *   心跳在 loopn%100==0 已发送，两条文本间隔 500 ms，不会互相覆盖发送缓冲。
         *   LSE 起振失败时 bsp_rtc_init 最长阻塞约 5 s（仅诊断构建），返回后重置周期基准
         *   避免 vTaskDelayUntil 补跑欠下的周期。
         */
        if (loopn == 50U)
        {
            m1_selftest_run();
            last = xTaskGetTickCount();
        }
        if ((loopn >= 250U) && ((loopn % 500U) == 250U))
        {
            m1_report_t rpt;
            size_t m1len;

            m1_selftest_sample();
            g_m1_report_count++;
            m1_selftest_fill(&rpt, (uint32_t)HAL_GetTick());
            m1len = m1_report_format(s_m1_line, sizeof(s_m1_line), &rpt);
            if ((m1len > 0U) && (m1len < sizeof(s_m1_line)))
            {
                (void)bsp_uart1_send_heartbeat((const uint8_t *)s_m1_line, (uint32_t)m1len);
            }
        }
        /*
         * 每 5 s 在 M1 行之后 500 ms（loopn%500==300）输出一行 "W ..." 写测结果：
         * eepw/eepr=24C02 写+校验/还原+比对；eeps=原值字节和；fst/fsum=W25Q128 末尾扇区
         * 写测状态与字节和。与 M1 行、心跳错开，避免发送缓冲在途被跳过。
         */
        if ((loopn >= 300U) && ((loopn % 500U) == 300U))
        {
            m1_wtest_t wt;
            size_t wlen;

            m1_wtest_fill(&wt);
            wlen = m1_wtest_format(s_w_line, sizeof(s_w_line), &wt);
            if ((wlen > 0U) && (wlen < sizeof(s_w_line)))
            {
                (void)bsp_uart1_send_heartbeat((const uint8_t *)s_w_line, (uint32_t)wlen);
            }
        }
        /*
         * 每 5 s 在 W 行之后 500 ms（loopn%500==350）输出一行 "A ..." 路线 A 24C02
         * 0x80..0xBF 核实结果：eepA=状态（0=跳过/1=已写待断电/2=断电保持成功，负值为错误码）、
         * eepAs=进入时 64 B 原值字节和。与 M1/W/心跳错开，避免发送缓冲在途被跳过。
         */
        if ((loopn >= 350U) && ((loopn % 500U) == 350U))
        {
            m1_eepa_t ep;
            size_t alen;

            m1_eepa_fill(&ep);
            alen = m1_eepa_format(s_a_line, sizeof(s_a_line), &ep);
            if ((alen > 0U) && (alen < sizeof(s_a_line)))
            {
                (void)bsp_uart1_send_heartbeat((const uint8_t *)s_a_line, (uint32_t)alen);
            }
        }
#endif

#ifdef M2_KEYPAD
        /* M2 键盘验证构建（-ExtraDefines M2_KEYPAD）：4x4 矩阵扫描并输出 "K ..." 行。 */
        m2_keypad_loop(loopn, (uint32_t)now);
#endif

#ifdef M2_HALL
        /* M2 霍尔验证构建（-ExtraDefines M2_HALL）：轮询 DOUT 并输出 "H ..." 行。 */
        m2_hall_loop(loopn, (uint32_t)now);
#endif

#ifdef M2_RGB
        /* M2 RGB 验证构建（-ExtraDefines M2_RGB）：逐色循环并输出 "RGB ..." 行。 */
        m2_rgb_loop(loopn, (uint32_t)now);
#endif

#ifdef M2_TTS
        /* M2 TTS 验证构建（-ExtraDefines M2_TTS）：读 USART1 输入经 USART6(PC6) 转发播报。 */
        m2_tts_loop(loopn, (uint32_t)now);
#endif

#ifdef M2_FINGER
        /* M2 指纹验证构建（-ExtraDefines M2_FINGER）：USART1 命令行经 USART2 操作 FPM10A。 */
        m2_finger_loop(loopn, (uint32_t)now);
#endif

#ifdef M2_RFID
        /* M2 RFID 验证构建（-ExtraDefines M2_RFID）：经 Bus 任务读卡并输出 "R ..." 行。 */
        m2_rfid_loop(loopn, (uint32_t)now);
#endif

#ifdef M2_ESP
        /* M2 ESP-01 验证构建（-ExtraDefines M2_ESP）：USART1 命令行经 USART3(DMA) 操作 ESP-01。 */
        m2_esp_loop(loopn, (uint32_t)now);
#endif

#ifdef LOCK_INTEG
        /* 板端存储注入必须在 lock_integ 初始化（loopn==20）之前：启动第 5 拍执行一次
         * （避开 loopn==0 首行心跳，避免 ST 行与心跳抢占发送缓冲）。
         * 分区未确认时不注入、不读写 Flash（管理写返回 -5）。 */
        if (loopn == 5u)
        {
            (void)rtos_store_board_boot();
        }
        /* P0 整机集成（-ExtraDefines LOCK_INTEG）：键盘 PIN / 指纹 / RFID + 声光 + 门态。 */
        lock_integ_loop(loopn, (uint32_t)now);
        /* 网络管理请求在 Input 上下文串行执行；异步终态在此回报（受理≠完成）。
         * ESP-01 桥接与 TLS/v6 由独立 Net 任务推进（rtos_start.c），不占用 Input 栈。 */
        rtos_admin_input_poll((uint32_t)now);
#endif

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
