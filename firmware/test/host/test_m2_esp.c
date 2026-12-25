/*
 * m2_esp 应用层主机单元测试（W01/W02/W07/S05）。
 * 用 esp_stub 替身隔离 HAL/RTOS，直接链接真实 m2_esp.c，经 m2_esp_loop(loopn, now) 驱动：
 *   - WC：USART1 控制台命令注入（bsp_uart1_read_rx）
 *   - ESP：USART3 RX 应答注入（bsp_usart3_read）与 TX 记录（bsp_usart3_send）
 *   - 可控时钟：测试自行递增 now_ms，每轮 +10 ms
 * 所有数据为合成数据，不打印真实口令。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "m2_esp.h"
#include "h1_io.h"
#include "bsp_usart3.h"

/* ---- stub BSP 诊断计数（test_m2_esp 提供定义） ---- */
volatile uint32_t g_esp_rx_bytes;
volatile uint32_t g_esp_rx_overflow;
volatile uint32_t g_esp_rx_errors;
volatile uint32_t g_esp_rx_ore;
volatile uint32_t g_esp_rx_fe;
volatile uint32_t g_esp_rx_ne;
volatile uint32_t g_esp_rx_pe;
volatile uint32_t g_esp_rx_recovery;
volatile uint32_t g_esp_rx_idle_cnt;
volatile uint32_t g_esp_tx_bytes;
volatile uint32_t g_esp_tx_done;
volatile uint32_t g_esp_tx_errors;

static unsigned g_checks = 0u;
static unsigned g_failed = 0u;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ---- USART1 控制台注入 ---- */
static uint8_t  g_con[1024];
static uint32_t g_con_len;
static uint32_t g_con_pos;
/* ---- USART3 RX 注入（模块→MCU） ---- */
static uint8_t  g_espin[4096];
static uint32_t g_espin_len;
static uint32_t g_espin_pos;
/* ---- USART3 TX 记录（MCU→模块 的 AT 命令与载荷） ---- */
static uint8_t  g_tx[16384];
static uint32_t g_tx_len;
static int      g_tx_calls;
static uint32_t g_tx_call_off[128];
static uint32_t g_tx_call_len[128];
/* ---- 诊断输出记录（m2→USART1） ---- */
static uint8_t  g_diag[16384];
static uint32_t g_diag_len;

static uint32_t g_loopn;
static uint32_t g_now;
static uint32_t g_baud = BSP_USART3_DEFAULT_BAUD;

/* ---------------- stub BSP 实现 ---------------- */
void bsp_usart3_init(uint32_t baud)
{
    g_baud = (baud == 0u) ? BSP_USART3_DEFAULT_BAUD : baud;
}

int bsp_usart3_set_baud(uint32_t baud)
{
    g_baud = baud;
    return 0;
}

uint32_t bsp_usart3_get_baud(void)
{
    return g_baud;
}

void bsp_usart3_service(void)
{
}

int bsp_usart3_tx_busy(void)
{
    return 0;
}

int bsp_usart3_send(const uint8_t *data, uint32_t len, uint32_t wait_prev_ms)
{
    (void)wait_prev_ms;
    if (g_tx_calls < 128)
    {
        g_tx_call_off[g_tx_calls] = g_tx_len;
        g_tx_call_len[g_tx_calls] = len;
    }
    if ((g_tx_len + len) < sizeof(g_tx))
    {
        memcpy(&g_tx[g_tx_len], data, len);
        g_tx_len += len;
    }
    g_tx_calls++;
    g_esp_tx_bytes += len;
    return 0;
}

uint32_t bsp_usart3_read(uint8_t *dst, uint32_t cap)
{
    uint32_t n = 0u;
    while ((g_espin_pos < g_espin_len) && (n < cap))
    {
        dst[n++] = g_espin[g_espin_pos++];
    }
    return n;
}

uint32_t bsp_uart1_read_rx(uint8_t *dst, uint32_t cap)
{
    uint32_t n = 0u;
    while ((g_con_pos < g_con_len) && (n < cap))
    {
        dst[n++] = g_con[g_con_pos++];
    }
    return n;
}

bsp_uart1_tx_result_t bsp_uart1_send_heartbeat(const uint8_t *data, uint32_t len)
{
    if ((g_diag_len + len) < sizeof(g_diag))
    {
        memcpy(&g_diag[g_diag_len], data, len);
        g_diag_len += len;
    }
    return BSP_UART1_TX_ACCEPTED;
}

/* ---------------- 夹具 ---------------- */
static void harness_reset(void)
{
    g_con_len = 0u; g_con_pos = 0u;
    g_espin_len = 0u; g_espin_pos = 0u;
    g_tx_len = 0u; g_tx_calls = 0;
    g_diag_len = 0u;
    g_esp_rx_bytes = 0u; g_esp_rx_overflow = 0u; g_esp_rx_ore = 0u;
    g_m2_esp_bin_pass = 0u; g_m2_esp_bin_fail = 0u; g_m2_esp_last_res = 0u;
    g_loopn = 20u;
    g_now = 0u;
    m2_esp_loop(20u, 0u); /* 触发 USART3/esp_at 初始化，输出 READY */
}

static void con_push(const char *s)
{
    size_t n = strlen(s);
    if ((g_con_len + n) < sizeof(g_con))
    {
        memcpy(&g_con[g_con_len], s, n);
        g_con_len += (uint32_t)n;
    }
}

static void esp_inject(const char *s)
{
    size_t n = strlen(s);
    if ((g_espin_len + n) < sizeof(g_espin))
    {
        memcpy(&g_espin[g_espin_len], s, n);
        g_espin_len += (uint32_t)n;
    }
}

static void pump(void)
{
    g_loopn++;
    g_now += 10u;
    m2_esp_loop(g_loopn, g_now);
}

static void drain(int rounds)
{
    int i;
    for (i = 0; i < rounds; i++)
    {
        pump();
    }
}

static int diag_has(const char *needle)
{
    size_t nl = strlen(needle);
    uint32_t i;
    if ((nl == 0u) || (g_diag_len < nl))
    {
        return 0;
    }
    for (i = 0u; (i + nl) <= g_diag_len; i++)
    {
        if (memcmp(&g_diag[i], needle, nl) == 0)
        {
            return 1;
        }
    }
    return 0;
}

static const char *last_tx_payload(uint32_t *out_len, int back)
{
    int idx = g_tx_calls - 1 - back;
    if ((idx < 0) || (idx >= 128))
    {
        *out_len = 0u;
        return NULL;
    }
    *out_len = g_tx_call_len[idx];
    return (const char *)&g_tx[g_tx_call_off[idx]];
}

/* ---------------- W01：忙时不得改写首包 ---------------- */
static void test_w01_busy_preserves_payload(void)
{
    uint32_t plen = 0u;
    const char *pl;

    harness_reset();
    esp_inject("CONNECT\r\n"); pump();       /* 建立 TCP 会话 */
    con_push("send AAAA\n"); pump();         /* 第一包：发 AT+CIPSEND=4，进入等提示符 */
    con_push("send B\n"); pump();            /* 第二条：忙，不得改写首包 */
    esp_inject(">"); pump();                 /* 迟到提示符：写第一包载荷 */
    drain(8);

    pl = last_tx_payload(&plen, 0);
    CHECK(pl != NULL && plen == 4u && memcmp(pl, "AAAA", 4u) == 0);
    CHECK(diag_has("ESP BUSY"));
}

/* ---------------- W02：回声必须精确且命中 SEND OK 才结算一次 ---------------- */
static void test_w02_echo_terminal_once(void)
{
    /* 正常：1 字节精确回声 + SEND OK → pass=1 fail=0 */
    harness_reset();
    esp_inject("CONNECT\r\n"); pump();
    con_push("bin 1\n"); pump();
    esp_inject(">"); pump();
    esp_inject("\r\n+IPD,1:\x1e\r\nSEND OK\r\n"); pump();
    drain(6);
    CHECK(g_m2_esp_bin_pass == 1u);
    CHECK(g_m2_esp_bin_fail == 0u);

    /* 异常：多出 1 字节且 SEND FAIL → 不得 pass，fail=1 */
    harness_reset();
    esp_inject("CONNECT\r\n"); pump();
    con_push("bin 1\n"); pump();
    esp_inject(">"); pump();
    esp_inject("\r\n+IPD,2:\x1eX\r\nSEND FAIL\r\n"); pump();
    drain(6);
    CHECK(g_m2_esp_bin_pass == 0u);
    CHECK(g_m2_esp_bin_fail >= 1u);

    /* 真实顺序（SEND OK 先到、+IPD 回声后到）——实板实测暴露：不得在 SEND OK 时提前结算 */
    harness_reset();
    esp_inject("CONNECT\r\n"); pump();
    con_push("bin 1\n"); pump();
    esp_inject(">"); pump();
    esp_inject("\r\nSEND OK\r\n"); pump();
    CHECK(g_m2_esp_bin_pass == 0u && g_m2_esp_bin_fail == 0u); /* SEND OK 时回声未到，不得结算 */
    esp_inject("\r\n+IPD,1:\x1e"); pump();                     /* 回声随后到达 */
    drain(6);
    CHECK(g_m2_esp_bin_pass == 1u);
    CHECK(g_m2_esp_bin_fail == 0u);
}

/* ---------------- W07：十进制参数溢出/越界必须拒绝 ---------------- */
static void test_w07_decimal_bounds(void)
{
    harness_reset();
    esp_inject("CONNECT\r\n"); pump();
    con_push("bin 4294967297\n"); pump();    /* 溢出绕回值：必须拒绝，不启动 */
    drain(6);
    CHECK(g_tx_calls == 0);
    CHECK(diag_has("ESP BIN ERR"));

    harness_reset();
    esp_inject("CONNECT\r\n"); pump();
    con_push("bin 1025\n"); pump();          /* 超范围 */
    drain(4);
    CHECK(g_tx_calls == 0);
    CHECK(diag_has("ESP BIN ERR"));

    harness_reset();
    esp_inject("CONNECT\r\n"); pump();
    con_push("bin 1024\n"); pump();          /* 合法上界：应启动 AT+CIPSEND */
    CHECK(g_tx_calls == 1);
}

/* ---------------- S05：非 bin 模式不得打印载荷预览 ---------------- */
static void test_s05_no_preview_no_secret(void)
{
    harness_reset();
    esp_inject("CONNECT\r\n"); pump();
    esp_inject("\r\n+IPD,8:SECRET99"); pump();
    drain(6);
    CHECK(!diag_has("preview"));
    CHECK(!diag_has("SECRET99"));
}

int main(void)
{
    test_w01_busy_preserves_payload();
    test_w02_echo_terminal_once();
    test_w07_decimal_bounds();
    test_s05_no_preview_no_secret();

    printf("test_m2_esp: %u checks, %u passed, %u failed\n",
           g_checks, g_checks - g_failed, g_failed);
    return (g_failed == 0u) ? 0 : 1;
}