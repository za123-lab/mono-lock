/*
 * M2 键盘验证实现（仅 M2_KEYPAD 构建路径被 Input 任务调用）。说明见 m2_keypad.h。
 */
#include <stddef.h>
#include "h1_io.h"
#include "bsp_keypad.h"
#include "keypad_matrix.h"
#include "key_input.h"
#include "keypad_report.h"
#include "m2_keypad.h"

volatile uint32_t g_m2_kpad_init_done;
volatile uint32_t g_m2_kpad_raw;
volatile uint32_t g_m2_kpad_held;
volatile uint32_t g_m2_kpad_ev_last;
volatile uint32_t g_m2_kpad_mode;
volatile uint32_t g_m2_kpad_len;
volatile uint32_t g_m2_kpad_ev_count;
volatile uint32_t g_m2_kpad_report_count;
volatile uint32_t g_m2_kpad_submit_count;
volatile uint32_t g_m2_kpad_tx_skip;

#define M2_KPAD_INIT_LOOP 20U   /* 启动约 200 ms 后初始化 */
#define M2_KPAD_PENDING_MS 200U /* 事件行最大排队重试时间 */

static keypad_matrix_t s_matrix;
static key_input_t s_input;
static uint16_t s_prev_raw;
static uint8_t s_prev_held;
static uint8_t s_prev_mode;
static uint8_t s_prev_len;
static uint8_t s_pending;
static uint8_t s_pending_ev;
static uint8_t s_pending_key;
static uint32_t s_pending_since;
static char s_line[KEYPAD_REPORT_LINE_MAX];

static void m2_try_send(uint32_t now_ms, int force)
{
    keypad_report_t rep;
    size_t len;

    if ((s_pending == 0U) && (force == 0))
    {
        return;
    }
    if ((s_pending != 0U) &&
        ((uint32_t)(now_ms - s_pending_since) > (uint32_t)M2_KPAD_PENDING_MS))
    {
        s_pending = 0U; /* 过期事件行丢弃，周期行会带上当前状态 */
    }
    if ((s_pending == 0U) && (force == 0))
    {
        return;
    }

    rep.raw = s_prev_raw;
    rep.held = s_prev_held;
    rep.ev = (s_pending != 0U) ? s_pending_ev : 0U;
    rep.key = (s_pending != 0U) ? s_pending_key : s_prev_held;
    rep.mode = s_prev_mode;
    rep.len = s_prev_len;
    rep.n = g_m2_kpad_report_count + 1U;

    len = keypad_report_format(s_line, sizeof(s_line), &rep);
    if ((len > 0U) && (len < sizeof(s_line)))
    {
        bsp_uart1_tx_result_t rc =
            bsp_uart1_send_heartbeat((const uint8_t *)s_line, (uint32_t)len);

        if (rc == BSP_UART1_TX_ACCEPTED)
        {
            g_m2_kpad_report_count++;
            s_pending = 0U;
        }
        else if (rc == BSP_UART1_TX_SKIPPED_BUSY)
        {
            g_m2_kpad_tx_skip++;
        }
        else
        {
            s_pending = 0U;
        }
    }
    else
    {
        s_pending = 0U;
    }
}

void m2_keypad_loop(uint32_t loopn, uint32_t now_ms)
{
    uint16_t raw;
    uint8_t held;
    keypad_events_t mev;
    key_input_result_t kr;
    key_input_event_t ev;

    if (loopn < M2_KPAD_INIT_LOOP)
    {
        return;
    }
    if (loopn == M2_KPAD_INIT_LOOP)
    {
        bsp_keypad_init();
        keypad_matrix_init(&s_matrix);
        key_input_init(&s_input, now_ms);
        s_prev_raw = 0U;
        s_prev_held = (uint8_t)KEYPAD_KEY_NONE;
        s_prev_mode = (uint8_t)KI_MODE_PIN;
        s_prev_len = 0U;
        s_pending = 0U;
        g_m2_kpad_init_done = 1U;
    }

    raw = bsp_keypad_scan();
    keypad_matrix_feed(&s_matrix, raw, &mev);
    held = keypad_matrix_held(&s_matrix);
    ev = key_input_tick(&s_input, held, now_ms, &kr);

    g_m2_kpad_raw = (uint32_t)raw;
    g_m2_kpad_held = (uint32_t)held;
    g_m2_kpad_mode = (uint32_t)kr.mode;
    g_m2_kpad_len = (uint32_t)kr.len;

    if (ev != KI_EV_NONE)
    {
        g_m2_kpad_ev_count++;
        g_m2_kpad_ev_last = (uint32_t)ev;
        if (ev == KI_EV_SUBMIT)
        {
            uint8_t pin[KEY_INPUT_BUF_MAX];
            int n = key_input_take_submit(&s_input, pin, (uint8_t)sizeof(pin));
            uint32_t i;

            if (n > 0)
            {
                g_m2_kpad_submit_count++;
            }
            /* 验证镜像不输出也不保留 PIN 数字。 */
            for (i = 0U; i < (uint32_t)sizeof(pin); i++)
            {
                pin[i] = 0U;
            }
        }
    }

    /* 状态变化或事件：排队一行即时报告。 */
    if ((ev != KI_EV_NONE) || (raw != s_prev_raw) || (mev.count > 0U) ||
        (held != s_prev_held) || (kr.mode != s_prev_mode) || (kr.len != s_prev_len))
    {
        s_pending = 1U;
        s_pending_ev = (uint8_t)ev;
        s_pending_key = held;
        s_pending_since = now_ms;
    }

    s_prev_raw = raw;
    s_prev_held = held;
    s_prev_mode = kr.mode;
    s_prev_len = kr.len;

    /* 每 1 s（与心跳错开 500 ms）强制一行周期状态。 */
    m2_try_send(now_ms, ((loopn % 100U) == 50U) ? 1 : 0);
}
