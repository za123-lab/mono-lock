/*
 * M2 霍尔验证实现（仅 M2_HALL 构建路径被 Input 任务调用）。说明见 m2_hall.h。
 */
#include <stddef.h>
#include "h1_io.h"
#include "bsp_hall.h"
#include "hall_sensor.h"
#include "hall_report.h"
#include "m2_hall.h"

volatile uint32_t g_m2_hall_init_done;
volatile uint32_t g_m2_hall_raw;
volatile uint32_t g_m2_hall_state;
volatile uint32_t g_m2_hall_age;
volatile uint32_t g_m2_hall_event_last;
volatile uint32_t g_m2_hall_event_count;
volatile uint32_t g_m2_hall_report_count;
volatile uint32_t g_m2_hall_tx_skip;

#define M2_HALL_INIT_LOOP     20U   /* 启动约 200 ms 后初始化 */
#define M2_HALL_PENDING_MS    200U  /* 事件行最大排队重试时间 */
#define M2_HALL_NEAR_LEVEL    0U    /* 默认“靠近”电平=低（0）；极性待实测确认，若相反改 1 */
#define M2_HALL_DEBOUNCE_MS   30U   /* 10 ms 轮询，30 ms 三帧去抖 */

static hall_sensor_t s_hall;
static uint8_t s_prev_raw;
static uint8_t s_prev_state;
static uint8_t s_pending;
static uint8_t s_pending_ev;
static uint32_t s_pending_since;
static char s_line[HALL_REPORT_LINE_MAX];

static void m2_try_send(uint32_t now_ms, int force)
{
    hall_report_t rep;
    size_t len;

    if ((s_pending == 0U) && (force == 0))
    {
        return;
    }
    if ((s_pending != 0U) &&
        ((uint32_t)(now_ms - s_pending_since) > (uint32_t)M2_HALL_PENDING_MS))
    {
        s_pending = 0U; /* 过期事件行丢弃，周期行会带上当前状态 */
    }
    if ((s_pending == 0U) && (force == 0))
    {
        return;
    }

    rep.raw = s_prev_raw;
    rep.near = s_hall.near_level;
    rep.state = s_prev_state;
    rep.ev = (s_pending != 0U) ? s_pending_ev : 0U;
    rep.age = hall_sensor_state_age_ms(&s_hall, now_ms);
    rep.n = g_m2_hall_report_count + 1U;

    len = hall_report_format(s_line, sizeof(s_line), &rep);
    if ((len > 0U) && (len < sizeof(s_line)))
    {
        bsp_uart1_tx_result_t rc =
            bsp_uart1_send_heartbeat((const uint8_t *)s_line, (uint32_t)len);

        if (rc == BSP_UART1_TX_ACCEPTED)
        {
            g_m2_hall_report_count++;
            s_pending = 0U;
        }
        else if (rc == BSP_UART1_TX_SKIPPED_BUSY)
        {
            g_m2_hall_tx_skip++;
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

void m2_hall_loop(uint32_t loopn, uint32_t now_ms)
{
    uint8_t raw;
    hall_state_t state;
    hall_event_t ev;

    if (loopn < M2_HALL_INIT_LOOP)
    {
        return;
    }
    if (loopn == M2_HALL_INIT_LOOP)
    {
        bsp_hall_init();
        hall_sensor_init(&s_hall, (uint8_t)M2_HALL_NEAR_LEVEL,
                         (uint32_t)M2_HALL_DEBOUNCE_MS, now_ms);
        s_prev_raw = 0U;
        s_prev_state = (uint8_t)HALL_STATE_UNKNOWN;
        s_pending = 0U;
        g_m2_hall_init_done = 1U;
    }

    raw = bsp_hall_read();
    ev = hall_sensor_feed(&s_hall, raw, now_ms);
    state = hall_sensor_state(&s_hall);

    g_m2_hall_raw = (uint32_t)raw;
    g_m2_hall_state = (uint32_t)state;
    g_m2_hall_age = hall_sensor_state_age_ms(&s_hall, now_ms);

    if (ev != HALL_EV_NONE)
    {
        g_m2_hall_event_count++;
        g_m2_hall_event_last = (uint32_t)ev;
    }

    /* 状态变化、电平变化或事件：排队一行即时报告。 */
    if ((ev != HALL_EV_NONE) || (raw != s_prev_raw) || ((uint8_t)state != s_prev_state))
    {
        s_pending = 1U;
        s_pending_ev = (uint8_t)ev;
        s_pending_since = now_ms;
    }

    s_prev_raw = raw;
    s_prev_state = (uint8_t)state;

    /* 每 1 s（与心跳错开 500 ms）强制一行周期状态。 */
    m2_try_send(now_ms, ((loopn % 100U) == 50U) ? 1 : 0);
}
