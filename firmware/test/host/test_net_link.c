/*
 * net_link 主机单测（v0.4.0 / 01 集成）：
 *   - 真实 esp_at.c + net_esp_sta.c + 本次新增 net_link.c；
 *   - USART3 bsp 与 rtos_admin_session_close 用本地桩记录调用；
 *   - 覆盖：空配置拒绝、AT 握手桥接、on_tcp 在线后通知、TCP 收发、+IPD 原样透传、
 *     断连清上层/撤销管理授权、配网独占进入/退出恢复、KEY3 5s 长按单次触发、D1 读写。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "net_link.h"
#include "bsp_usart3.h"

/* 主机测试钩子（net_link.c 内 NET_LINK_HOST_TEST 提供） */
void net_link_host_set_key3(int down);
int net_link_host_led(void);

static unsigned g_checks = 0u;
static unsigned g_failed = 0u;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ---- bsp_usart3 桩 ---- */
static uint8_t g_rx[256];
static size_t g_rx_len;
static uint8_t g_tx[8192];
static size_t g_tx_len;
static int g_bsp_init_calls;
static int g_bsp_flush_calls;
static int g_bsp_service_calls;

void bsp_usart3_init(uint32_t baud)
{
    (void)baud;
    g_bsp_init_calls++;
}

void bsp_usart3_service(void)
{
    g_bsp_service_calls++;
}

int bsp_usart3_send(const uint8_t *data, uint32_t len, uint32_t wait_prev_ms)
{
    (void)wait_prev_ms;
    if ((g_tx_len + len) > sizeof(g_tx)) { return -1; }
    memcpy(&g_tx[g_tx_len], data, len);
    g_tx_len += len;
    return 0;
}

uint32_t bsp_usart3_read(uint8_t *dst, uint32_t cap)
{
    size_t n = g_rx_len;
    if (n > (size_t)cap) { n = (size_t)cap; }
    if (n == 0u) { return 0u; }
    memcpy(dst, g_rx, n);
    memmove(g_rx, &g_rx[n], g_rx_len - n);
    g_rx_len -= n;
    return (uint32_t)n;
}

void bsp_usart3_flush_rx(void)
{
    g_bsp_flush_calls++;
    g_rx_len = 0u;
}

/* ---- rtos_admin 桩 ---- */
static int g_admin_close_calls;
static uint32_t g_admin_close_sid;

void rtos_admin_session_close(uint32_t session_id)
{
    g_admin_close_calls++;
    g_admin_close_sid = session_id;
}

/* ---- TLS 上层桩 ---- */
typedef struct
{
    int tcp_events;
    int last_tcp;
    int rx_events;
    uint8_t rx[256];
    size_t rx_len;
    int tx_done;
    int last_ok;
    int state_events;
    net_esp_sta_state_t last_state;
} tls_ctx_t;

static tls_ctx_t g_ctx;

static void tls_on_tcp(void *user, int connected)
{
    tls_ctx_t *c = (tls_ctx_t *)user;
    c->tcp_events++;
    c->last_tcp = connected;
}

static size_t tls_on_rx(void *user, const uint8_t *data, size_t len)
{
    tls_ctx_t *c = (tls_ctx_t *)user;
    size_t n = len;
    if ((c->rx_len + n) > sizeof(c->rx)) { n = sizeof(c->rx) - c->rx_len; }
    memcpy(&c->rx[c->rx_len], data, n);
    c->rx_len += n;
    c->rx_events++;
    return n;
}

static void tls_on_state(void *user, net_esp_sta_state_t st)
{
    tls_ctx_t *c = (tls_ctx_t *)user;
    c->state_events++;
    c->last_state = st;
}

static void tls_on_tx_done(void *user, int ok)
{
    tls_ctx_t *c = (tls_ctx_t *)user;
    c->tx_done++;
    c->last_ok = ok;
}

static void reset_tx(void)
{
    g_tx_len = 0u;
    memset(g_tx, 0, sizeof(g_tx));
}

static void push_rx(const char *s)
{
    size_t n = strlen(s);
    memcpy(&g_rx[g_rx_len], s, n);
    g_rx_len += n;
}

static int tx_has(const char *needle)
{
    size_t n = strlen(needle);
    size_t i;
    if (n == 0u) { return 1; }
    if (n > g_tx_len) { return 0; }
    for (i = 0u; (i + n) <= g_tx_len; i++)
    {
        if (memcmp(&g_tx[i], needle, n) == 0) { return 1; }
    }
    return 0;
}

static void expect_tx(const char *needle)
{
    if (!tx_has(needle))
    {
        fprintf(stderr, "tx_len=%u want=[%s] got=[%.*s]\n",
                (unsigned)g_tx_len, needle, (int)g_tx_len, (const char *)g_tx);
    }
    CHECK(tx_has(needle));
}

/* 从状态机起跑推进到 ONLINE；返回推进后的时间。 */
static uint32_t run_to_online(uint32_t now)
{
    reset_tx();
    net_link_loop(now);
    expect_tx("AT\r\n");
    now += 10u;

    push_rx("OK\r\n"); reset_tx(); net_link_loop(now); expect_tx("ATE0\r\n"); now += 10u;
    push_rx("OK\r\n"); reset_tx(); net_link_loop(now); expect_tx("AT+GMR\r\n"); now += 10u;
    push_rx("AT version:1.2.0.0\r\nOK\r\n"); reset_tx(); net_link_loop(now);
    expect_tx("AT+CWMODE=1\r\n"); now += 10u;
    push_rx("OK\r\n"); reset_tx(); net_link_loop(now); expect_tx("AT+CIPMUX=0\r\n"); now += 10u;
    push_rx("OK\r\n"); reset_tx(); net_link_loop(now); expect_tx("AT+CIPMODE=0\r\n"); now += 10u;
    push_rx("OK\r\n"); reset_tx(); net_link_loop(now); expect_tx("AT+CIPDINFO=0\r\n"); now += 10u;
    push_rx("OK\r\n"); reset_tx(); net_link_loop(now); expect_tx("AT+CIFSR\r\n"); now += 10u;
    push_rx("+CIFSR:STAIP,\"192.168.1.50\"\r\nOK\r\n");
    reset_tx(); net_link_loop(now);
    expect_tx("AT+CIPSTART=\"TCP\",\"192.168.1.10\",4001\r\n"); now += 10u;

    push_rx("CONNECT\r\n\r\nOK\r\n");
    net_link_loop(now);
    now += 10u;
    return now;
}

static void test_net_link_flow(void)
{
    net_esp_sta_cfg_t cfg;
    net_link_tls_t tls;
    uint32_t now;
    int admin_before;

    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&cfg, 0, sizeof(cfg));
    memset(&tls, 0, sizeof(tls));
    tls.user = &g_ctx;
    tls.on_tcp = tls_on_tcp;
    tls.on_rx = tls_on_rx;
    tls.on_state = tls_on_state;
    tls.on_tx_done = tls_on_tx_done;

    printf("== net_link: 空配置不联网/不报成功 ==\n");
    CHECK(net_link_boot() == -1);
    CHECK(g_bsp_init_calls == 1);
    CHECK(g_tx_len == 0u);
    CHECK(net_link_tcp_up() == 0);
    CHECK(net_link_state() == NET_ESP_STA_IDLE);
    CHECK(net_link_tcp_send((const uint8_t *)"x", 1u, 100u) < 0);
    CHECK(g_net_link_tcp_tx_deny == 1u);
    /* 空配置下 07 仍可进入配网独占通道；退出恢复返回 -1（不伪造联网）。 */
    CHECK(net_link_prov_enter() == 0);
    CHECK(net_link_prov_active() == 1);
    CHECK(net_link_prov_exit() == -1);
    CHECK(net_link_prov_active() == 0);

    printf("== net_link: 本地配置注入 + AT 桥接 + ONLINE ==\n");
    cfg.ssid = "lock-test-ap";
    cfg.password = "test-pass-12345678";
    cfg.gateway_host = "192.168.1.10";
    cfg.gateway_port = 4001u;
    cfg.retry_min_ms = 1000u;
    cfg.retry_max_ms = 8000u;
    admin_before = g_admin_close_calls;
    CHECK(net_link_start(&cfg, &tls) == 0);
    CHECK(g_admin_close_calls == admin_before);
    now = 100u;
    now = run_to_online(now);
    CHECK(net_link_state() == NET_ESP_STA_ONLINE);
    CHECK(net_link_tcp_up() == 1);
    CHECK(g_ctx.tcp_events == 1 && g_ctx.last_tcp == 1);
    CHECK(g_net_link_tcp_up_count == 1u);
    CHECK(strcmp(net_link_ip(), "192.168.1.50") == 0);
    CHECK(g_bsp_service_calls > 0);

    printf("== net_link: TCP 发送（CIPSEND）与完成回调 ==\n");
    reset_tx();
    CHECK(net_link_tcp_send((const uint8_t *)"xyz", 3u, 1000u) == 0);
    expect_tx("AT+CIPSEND=3\r\n");
    CHECK(g_net_link_tcp_tx_accept == 1u);
    push_rx("> ");
    net_link_loop(now); now += 10u;
    CHECK(tx_has("xyz"));
    push_rx("SEND OK\r\n");
    net_link_loop(now); now += 10u;
    CHECK(g_ctx.tx_done == 1 && g_ctx.last_ok == 1);
    CHECK(g_net_link_tcp_tx_ok == 1u && g_net_link_tcp_tx_fail == 0u);

    printf("== net_link: +IPD 原始字节透传（含 CR/LF，不改写） ==\n");
    push_rx("+IPD,4:A\r\nB");
    net_link_loop(now); now += 10u;
    CHECK(g_ctx.rx_events == 1);
    CHECK(g_ctx.rx_len == 4u);
    CHECK(memcmp(g_ctx.rx, "A\r\nB", 4u) == 0);
    CHECK(g_net_link_rx_to_tls == 4u && g_net_link_rx_unbound == 0u);

    printf("== net_link: CLOSED 断连清上层/撤销管理授权并退避 ==\n");
    admin_before = g_admin_close_calls;
    push_rx("CLOSED\r\n");
    net_link_loop(now); now += 10u;
    CHECK(net_link_state() == NET_ESP_STA_BACKOFF);
    CHECK(net_link_tcp_up() == 0);
    CHECK(g_ctx.tcp_events == 2 && g_ctx.last_tcp == 0);
    CHECK(g_admin_close_calls == admin_before + 1);
    CHECK(g_admin_close_sid == 0u);
    CHECK(g_net_link_tcp_down_count == 1u);

    printf("== net_link: 退避到期重连 + 配网独占 enter/exit ==\n");
    now += 1000u;
    now = run_to_online(now);
    CHECK(net_link_tcp_up() == 1);
    CHECK(g_ctx.tcp_events == 3 && g_ctx.last_tcp == 1);
    CHECK(g_net_link_tcp_up_count == 2u);

    admin_before = g_admin_close_calls;
    CHECK(net_link_prov_enter() == 0);
    CHECK(net_link_prov_active() == 1);
    CHECK(net_link_state() == NET_ESP_STA_IDLE);
    CHECK(net_link_tcp_up() == 0);
    CHECK(g_ctx.tcp_events == 4 && g_ctx.last_tcp == 0);
    CHECK(g_admin_close_calls >= admin_before + 1);
    /* 配网期间 net_link_loop 不消费 USART3 RX。 */
    reset_tx();
    push_rx("AT\r\nOK\r\n");
    net_link_loop(now); now += 10u;
    CHECK(g_tx_len == 0u);
    CHECK(g_rx_len == 8u);
    CHECK(net_link_prov_exit() == 0);
    CHECK(net_link_prov_active() == 0);
    CHECK(net_link_state() == NET_ESP_STA_PROBING);
    CHECK(g_rx_len == 0u); /* restore 清空旧 RX，避免配网残留混入 AT 状态机 */
    now = run_to_online(now);
    CHECK(net_link_tcp_up() == 1);
    CHECK(g_net_link_tcp_up_count == 3u);

    printf("== net_link: TLS 未接入时 +IPD 计入 unbound 不报成功 ==\n");
    net_link_set_tls(NULL);
    push_rx("+IPD,2:hi");
    net_link_loop(now); now += 10u;
    CHECK(g_net_link_rx_unbound == 2u);
    CHECK(net_link_tcp_up() == 1); /* 桥接层仍在线；上层会话由网络组实现 */

    printf("== net_link: KEY3(PE4) 5s 长按单次触发 + D1(PF9) ==\n");
    {
        uint32_t t = 0u;
        int triggers = 0;
        int i;

        net_link_prov_gpio_init();
        net_link_prov_led(1);
        CHECK(net_link_host_led() == 1);
        net_link_prov_led(0);
        CHECK(net_link_host_led() == 0);

        net_link_host_set_key3(1);
        for (i = 0; i <= 550; i++) /* 0..5500ms, 步进 10ms */
        {
            triggers += net_link_prov_key_poll(t);
            t += 10u;
        }
        CHECK(triggers == 1); /* 满 5s 仅进入一次，继续按住不重复触发 */

        net_link_host_set_key3(0);
        for (i = 0; i < 10; i++) { triggers += net_link_prov_key_poll(t); t += 10u; }
        CHECK(triggers == 1);

        net_link_host_set_key3(1);
        for (i = 0; i < 300; i++) /* 只按 3s：不触发 */
        {
            triggers += net_link_prov_key_poll(t);
            t += 10u;
        }
        CHECK(triggers == 1);

        net_link_host_set_key3(0);
        for (i = 0; i < 5; i++) { triggers += net_link_prov_key_poll(t); t += 10u; }
        net_link_host_set_key3(1);
        for (i = 0; i < 600; i++) /* 再次满 5s：重新触发一次 */
        {
            triggers += net_link_prov_key_poll(t);
            t += 10u;
        }
        CHECK(triggers == 2);
    }
}

int main(void)
{
    test_net_link_flow();
    printf("test_net_link: %u checks, %u passed, %u failed\n",
           g_checks, g_checks - g_failed, g_failed);
    return (g_failed == 0u) ? 0 : 1;
}
