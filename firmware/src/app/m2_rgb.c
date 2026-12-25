/*
 * M2 RGB 验证实现（仅 M2_RGB 构建路径被 Input 任务调用）。说明见 m2_rgb.h。
 */
#include <stddef.h>
#include "h1_io.h"
#include "bsp_rgb.h"
#include "rgb_report.h"
#include "rgb_indicator.h"
#include "m2_rgb.h"

volatile uint32_t g_m2_rgb_init_done;
volatile uint32_t g_m2_rgb_bits;
volatile uint32_t g_m2_rgb_step;
volatile uint32_t g_m2_rgb_report_count;
volatile uint32_t g_m2_rgb_tx_skip;

#define M2_RGB_INIT_LOOP    20U   /* 启动约 200 ms 后初始化 */
#define M2_RGB_DWELL_LOOPS  100U  /* 100 × 10 ms = 1 s 换一种颜色 */
#define M2_RGB_PENDING_MS   200U  /* 报告行最大排队重试时间 */

static const uint8_t s_seq[] = {
    (uint8_t)RGB_COLOR_RED,
    (uint8_t)RGB_COLOR_GREEN,
    (uint8_t)RGB_COLOR_BLUE,
    (uint8_t)RGB_COLOR_YELLOW,
    (uint8_t)RGB_COLOR_CYAN,
    (uint8_t)RGB_COLOR_MAGENTA,
    (uint8_t)RGB_COLOR_WHITE,
    (uint8_t)RGB_COLOR_OFF
};
#define M2_RGB_SEQ_LEN ((uint32_t)(sizeof(s_seq) / sizeof(s_seq[0])))

static uint8_t s_step;
static uint8_t s_pending;
static uint8_t s_pending_bits;
static uint32_t s_pending_since;
static char s_line[RGB_REPORT_LINE_MAX];

static void m2_try_send(uint32_t now_ms)
{
    rgb_report_t rep;
    size_t len;

    if (s_pending == 0U)
    {
        return;
    }
    if ((uint32_t)(now_ms - s_pending_since) > (uint32_t)M2_RGB_PENDING_MS)
    {
        s_pending = 0U;
        return;
    }

    rep.r = ((s_pending_bits & 0x01U) != 0U) ? 1U : 0U;
    rep.g = ((s_pending_bits & 0x02U) != 0U) ? 1U : 0U;
    rep.b = ((s_pending_bits & 0x04U) != 0U) ? 1U : 0U;
    rep.n = g_m2_rgb_report_count + 1U;

    len = rgb_report_format(s_line, sizeof(s_line), &rep);
    if ((len > 0U) && (len < sizeof(s_line)))
    {
        bsp_uart1_tx_result_t rc =
            bsp_uart1_send_heartbeat((const uint8_t *)s_line, (uint32_t)len);

        if (rc == BSP_UART1_TX_ACCEPTED)
        {
            g_m2_rgb_report_count++;
            s_pending = 0U;
        }
        else if (rc == BSP_UART1_TX_SKIPPED_BUSY)
        {
            g_m2_rgb_tx_skip++;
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

static void m2_show(uint32_t step, uint32_t now_ms)
{
    uint8_t bits = s_seq[step];

    bsp_rgb_show_bits(bits);
    g_m2_rgb_bits = (uint32_t)bits;
    g_m2_rgb_step = step;
    s_pending = 1U;
    s_pending_bits = bits;
    s_pending_since = now_ms;
}

void m2_rgb_loop(uint32_t loopn, uint32_t now_ms)
{
    if (loopn < M2_RGB_INIT_LOOP)
    {
        return;
    }
    if (loopn == M2_RGB_INIT_LOOP)
    {
        bsp_rgb_init();
        s_step = 0U;
        g_m2_rgb_init_done = 1U;
        m2_show(0U, now_ms);
    }
    else if (((loopn - M2_RGB_INIT_LOOP) % M2_RGB_DWELL_LOOPS) == 0U)
    {
        s_step = (uint8_t)((s_step + 1U) % M2_RGB_SEQ_LEN);
        m2_show(s_step, now_ms);
    }

    m2_try_send(now_ms);
}
