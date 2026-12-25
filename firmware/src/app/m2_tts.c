#ifdef M2_TTS
/*
 * M2/VO1 TTS 透传验证实现（仅 M2_TTS 构建路径被 Input 任务调用）。说明见 m2_tts.h。
 * 整个文件受 M2_TTS 宏保护：默认构建为空翻译单元，不引用 USART6/PC6 或 USART1 读取符号。
 */
#include <stddef.h>
#include <string.h>
#include "h1_io.h"
#include "bsp_usart6_tx.h"
#include "tts_catalog.h"
#include "m2_tts.h"

volatile uint32_t g_m2_tts_init_done;
volatile uint32_t g_m2_tts_lines;
volatile uint32_t g_m2_tts_spoken;
volatile uint32_t g_m2_tts_bad;
volatile uint32_t g_m2_tts_last_id;
volatile uint32_t g_m2_tts_last_len;
volatile uint32_t g_m2_tts_last_rc;
volatile uint32_t g_m2_tts_overflow;

#define M2_TTS_INIT_LOOP  20U    /* 启动约 200 ms 后初始化 USART6 */
#define M2_TTS_LINE_MAX   512U   /* 行缓冲；最大载荷 420B + 余量 */

static uint8_t  s_line[M2_TTS_LINE_MAX];
static uint16_t s_len;
static uint8_t  s_overflow;

/* 回一行诊断（尽量直观，用户在看串口助手）。经 USART1 非阻塞发送。 */
static void reply(const char *text)
{
    size_t len = strlen(text);

    if (len > 0U)
    {
        (void)bsp_uart1_send_heartbeat((const uint8_t *)text, (uint32_t)len);
    }
}

/* 行内容是否为纯数字提示号（1..TTS_ID_COUNT-1）；是则写 *out_id 返回 1。
 * 不使用 strtol（避免 locale/前导空白歧义），逐位判定。 */
static int line_is_selector(const uint8_t *s, uint16_t n, uint8_t *out_id)
{
    uint32_t v = 0U;
    uint16_t i;

    if ((n == 0U) || (n > 3U))
    {
        return 0;
    }
    for (i = 0U; i < n; i++)
    {
        if ((s[i] < (uint8_t)'0') || (s[i] > (uint8_t)'9'))
        {
            return 0;
        }
        v = (v * 10U) + (uint32_t)(s[i] - (uint8_t)'0');
    }
    if ((v < 1U) || (v >= (uint32_t)TTS_ID_COUNT))
    {
        return 0;
    }
    *out_id = (uint8_t)v;
    return 1;
}

/* 把一段 GBK 字节发给 TTS 并更新计数。 */
static void speak(const uint8_t *payload, uint16_t len, uint32_t id)
{
    int rc;

    rc = bsp_usart6_tx_send(payload, (uint32_t)len);
    g_m2_tts_last_id = id;
    g_m2_tts_last_len = (uint32_t)len;
    g_m2_tts_last_rc = (rc == 0) ? 1U : 0U;
    if (rc == 0)
    {
        g_m2_tts_spoken++;
    }
    else
    {
        g_m2_tts_bad++;
    }
}

static void process_line(void)
{
    uint8_t id;

    g_m2_tts_lines++;
    if (s_len == 0U)
    {
        return;
    }

    if (line_is_selector(s_line, s_len, &id) != 0)
    {
        const tts_catalog_entry_t *e = tts_catalog_lookup(id);

        if (e != NULL)
        {
            speak(e->payload, e->len, (uint32_t)id);
            reply("TTS OK\r\n");
        }
        else
        {
            g_m2_tts_bad++;
            reply("TTS BAD\r\n");
        }
        return;
    }

    /* 非数字：按 GBK 结构校验后原样透传，非法（如 UTF-8）拒发，提示改用提示号。 */
    if (tts_catalog_check_payload(s_line, s_len) == TTS_PAYLOAD_OK)
    {
        speak(s_line, s_len, 0U);
        reply("TTS OK\r\n");
    }
    else
    {
        g_m2_tts_bad++;
        reply("TTS BAD\r\n");
    }
}

void m2_tts_loop(uint32_t loopn, uint32_t now_ms)
{
    uint8_t tmp[64];
    uint32_t n;
    uint32_t i;

    (void)now_ms;

    if (loopn < M2_TTS_INIT_LOOP)
    {
        return;
    }
    if (loopn == M2_TTS_INIT_LOOP)
    {
        bsp_usart6_tx_init();
        s_len = 0U;
        s_overflow = 0U;
        g_m2_tts_init_done = 1U;
        reply("TTS READY\r\n");
    }

    n = bsp_uart1_read_rx(tmp, (uint32_t)sizeof(tmp));
    for (i = 0U; i < n; i++)
    {
        uint8_t b = tmp[i];

        if (b == (uint8_t)'\r')
        {
            continue; /* 兼容 \r\n：\r 直接忽略 */
        }
        if (b == (uint8_t)'\n')
        {
            process_line();
            s_len = 0U;
            s_overflow = 0U;
        }
        else if (s_overflow == 0U)
        {
            if (s_len < (uint16_t)(M2_TTS_LINE_MAX - 1U))
            {
                s_line[s_len] = b;
                s_len++;
            }
            else
            {
                s_overflow = 1U; /* 超长：丢弃整行，等待下一个换行复位 */
                g_m2_tts_overflow++;
            }
        }
        else
        {
            /* 已溢出仍收到非换行字节：继续丢弃直到换行复位。 */
        }
    }
}
#endif /* M2_TTS */
