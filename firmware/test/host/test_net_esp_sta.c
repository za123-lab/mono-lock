/*
 * net_esp_sta 主机单元测试（v0.4.0 / N1 新增：ESP-01 实际联网状态机）。
 * 只验证本轮新增内容：AT 初始化序列、已有 IP 跳过入网、无 IP 时 CWJAP 入网、
 * CIFSR 取 IP、CIPSTART 建链、+IPD 透传、CLOSED 回退重试、CWJAP 失败退避。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "net_esp_sta.h"

static unsigned g_checks = 0u;
static unsigned g_failed = 0u;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

typedef struct
{
    uint8_t  tx[8192];
    size_t   tx_len;
    uint8_t  rx[256];
    size_t   rx_len;
    int      ip_events;
    char     last_ip[32];
    int      tcp_events;
    int      last_tcp;
    int      tx_done;
    int      last_tx_ok;
    net_esp_sta_state_t last_state;
    int      state_events;
} ctx_t;

static int cb_write(void *user, const uint8_t *data, size_t len)
{
    ctx_t *c = (ctx_t *)user;
    if ((c->tx_len + len) > sizeof(c->tx)) { return -1; }
    memcpy(&c->tx[c->tx_len], data, len);
    c->tx_len += len;
    return 0;
}

static void cb_state(void *user, net_esp_sta_state_t st)
{
    ctx_t *c = (ctx_t *)user;
    c->last_state = st;
    c->state_events++;
}

static void cb_ip(void *user, const char *ip)
{
    ctx_t *c = (ctx_t *)user;
    c->ip_events++;
    snprintf(c->last_ip, sizeof(c->last_ip), "%s", ip);
}

static void cb_tcp(void *user, int connected)
{
    ctx_t *c = (ctx_t *)user;
    c->tcp_events++;
    c->last_tcp = connected;
}

static size_t cb_rx(void *user, const uint8_t *data, size_t len)
{
    ctx_t *c = (ctx_t *)user;
    size_t take = len;
    if ((c->rx_len + take) > sizeof(c->rx)) { take = sizeof(c->rx) - c->rx_len; }
    memcpy(&c->rx[c->rx_len], data, take);
    c->rx_len += take;
    return take;
}

static void cb_tx_done(void *user, int ok)
{
    ctx_t *c = (ctx_t *)user;
    c->tx_done++;
    c->last_tx_ok = ok;
}

static void reset_tx(ctx_t *c)
{
    c->tx_len = 0u;
    memset(c->tx, 0, sizeof(c->tx));
}

static void feed(net_esp_sta_t *sta, const char *s, uint32_t now)
{
    net_esp_sta_feed(sta, (const uint8_t *)s, strlen(s), now);
}

static int has_bytes(const uint8_t *hay, size_t hay_len, const char *needle)
{
    size_t n = strlen(needle);
    size_t i;

    if (n == 0u) { return 1; }
    if (n > hay_len) { return 0; }
    for (i = 0u; (i + n) <= hay_len; i++)
    {
        if (memcmp(&hay[i], needle, n) == 0) { return 1; }
    }
    return 0;
}

static void expect_tx(ctx_t *c, const char *needle)
{
    if (!has_bytes(c->tx, c->tx_len, needle))
    {
        fprintf(stderr, "tx_len=%u want=[%s] got=[%.*s]\n",
                (unsigned)c->tx_len, needle, (int)c->tx_len, (const char *)c->tx);
    }
    CHECK(has_bytes(c->tx, c->tx_len, needle));
}

static void run_to_cifsr(net_esp_sta_t *sta, ctx_t *c, uint32_t *now)
{
    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    expect_tx(c, "AT\r\n");
    feed(sta, "OK\r\n", *now); *now += 10u;

    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    expect_tx(c, "ATE0\r\n");
    feed(sta, "OK\r\n", *now); *now += 10u;

    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    expect_tx(c, "AT+GMR\r\n");
    feed(sta, "AT version:1.2.0.0\r\nOK\r\n", *now); *now += 10u;

    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    expect_tx(c, "AT+CWMODE=1\r\n");
    feed(sta, "OK\r\n", *now); *now += 10u;

    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    expect_tx(c, "AT+CIPMUX=0\r\n");
    feed(sta, "OK\r\n", *now); *now += 10u;

    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    expect_tx(c, "AT+CIPMODE=0\r\n");
    feed(sta, "OK\r\n", *now); *now += 10u;

    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    expect_tx(c, "AT+CIPDINFO=0\r\n");
    feed(sta, "OK\r\n", *now); *now += 10u;

    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    expect_tx(c, "AT+CIFSR\r\n");
}

static void make_cfg(net_esp_sta_cfg_t *cfg)
{
    cfg->ssid = "lock-test-ap";
    cfg->password = "test-pass-12345678";
    cfg->gateway_host = "192.168.1.10";
    cfg->gateway_port = 4001u;
    cfg->retry_min_ms = 1000u;
    cfg->retry_max_ms = 8000u;
}

static void test_cfg_validation(void)
{
    net_esp_sta_t sta;
    net_esp_sta_cfg_t cfg;
    net_esp_sta_cb_t cb;
    ctx_t c;

    memset(&c, 0, sizeof(c));
    memset(&cb, 0, sizeof(cb));
    cb.user = &c;
    cb.write = cb_write;

    make_cfg(&cfg);
    cfg.ssid = "";
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) != 0);
    make_cfg(&cfg);
    cfg.password = "short";
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) != 0);
    make_cfg(&cfg);
    cfg.gateway_port = 0u;
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) != 0);
    make_cfg(&cfg);
    cfg.retry_min_ms = 500u;
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) != 0);
}

static void test_existing_ip_skips_join_and_tcp(void)
{
    net_esp_sta_t sta;
    net_esp_sta_cfg_t cfg;
    net_esp_sta_cb_t cb;
    ctx_t c;
    uint32_t now = 100u;

    memset(&c, 0, sizeof(c));
    memset(&cb, 0, sizeof(cb));
    cb.user = &c;
    cb.write = cb_write;
    cb.on_state = cb_state;
    cb.on_ip = cb_ip;
    cb.on_tcp = cb_tcp;
    cb.on_rx = cb_rx;
    cb.on_tx_done = cb_tx_done;
    make_cfg(&cfg);
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) == 0);

    run_to_cifsr(&sta, &c, &now);
    feed(&sta, "+CIFSR:STAIP,\"192.168.1.50\"\r\nOK\r\n", now);
    now += 10u;

    reset_tx(&c);
    net_esp_sta_loop(&sta, now);
    expect_tx(&c, "AT+CIPSTART=\"TCP\",\"192.168.1.10\",4001\r\n");
    CHECK(!has_bytes(c.tx, c.tx_len, "AT+CWJAP"));
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_TCP);
    CHECK(c.ip_events == 1 && strcmp(c.last_ip, "192.168.1.50") == 0);

    feed(&sta, "CONNECT\r\n\r\nOK\r\n", now);
    now += 10u;
    net_esp_sta_loop(&sta, now);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_ONLINE);
    CHECK(c.tcp_events == 1 && c.last_tcp == 1);

    /* +IPD 二进制原样交给上层 */
    feed(&sta, "+IPD,4:ABCD", now);
    CHECK(c.rx_len == 4u && memcmp(c.rx, "ABCD", 4u) == 0);

    /* ONLINE 发送走显式 CIPSEND，完成回调 SEND OK */
    reset_tx(&c);
    CHECK(net_esp_sta_send(&sta, (const uint8_t *)"xyz", 3u, now, 1000u) == 0);
    expect_tx(&c, "AT+CIPSEND=3\r\n");
    feed(&sta, "> ", now);
    now += 10u;
    CHECK(has_bytes(c.tx, c.tx_len, "xyz"));
    feed(&sta, "SEND OK\r\n", now);
    CHECK(c.tx_done == 1 && c.last_tx_ok == 1);

    /* TCP CLOSED → 退避，到期后从 AT 重新探测 */
    feed(&sta, "CLOSED\r\n", now);
    now += 10u;
    net_esp_sta_loop(&sta, now);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_BACKOFF);
    CHECK(c.tcp_events == 2 && c.last_tcp == 0);
    net_esp_sta_loop(&sta, now + 999u);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_BACKOFF);
    reset_tx(&c);
    net_esp_sta_loop(&sta, now + 1000u);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_PROBING);
    expect_tx(&c, "AT\r\n");
}

static void test_join_then_tcp(void)
{
    net_esp_sta_t sta;
    net_esp_sta_cfg_t cfg;
    net_esp_sta_cb_t cb;
    ctx_t c;
    uint32_t now = 100u;

    memset(&c, 0, sizeof(c));
    memset(&cb, 0, sizeof(cb));
    cb.user = &c;
    cb.write = cb_write;
    cb.on_state = cb_state;
    cb.on_ip = cb_ip;
    cb.on_tcp = cb_tcp;
    make_cfg(&cfg);
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) == 0);

    run_to_cifsr(&sta, &c, &now);
    feed(&sta, "+CIFSR:STAIP,\"0.0.0.0\"\r\nOK\r\n", now);
    now += 10u;

    reset_tx(&c);
    net_esp_sta_loop(&sta, now);
    expect_tx(&c, "AT+CWJAP=\"lock-test-ap\",\"test-pass-12345678\"\r\n");
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_JOINING);
    feed(&sta, "WIFI CONNECTED\r\nWIFI GOT IP\r\nOK\r\n", now);
    now += 10u;

    reset_tx(&c);
    net_esp_sta_loop(&sta, now);
    expect_tx(&c, "AT+CIFSR\r\n");
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_GETTING_IP);
    feed(&sta, "+CIFSR:STAIP,\"192.168.1.77\"\r\nOK\r\n", now);
    now += 10u;

    reset_tx(&c);
    net_esp_sta_loop(&sta, now);
    expect_tx(&c, "AT+CIPSTART=\"TCP\",\"192.168.1.10\",4001\r\n");
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_TCP);
    feed(&sta, "CONNECT\r\n\r\nOK\r\n", now);
    now += 10u;
    net_esp_sta_loop(&sta, now);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_ONLINE);
    CHECK(strcmp(net_esp_sta_ip(&sta), "192.168.1.77") == 0);
}

static void test_join_fail_backoff_no_tcp(void)
{
    net_esp_sta_t sta;
    net_esp_sta_cfg_t cfg;
    net_esp_sta_cb_t cb;
    ctx_t c;
    uint32_t now = 100u;

    memset(&c, 0, sizeof(c));
    memset(&cb, 0, sizeof(cb));
    cb.user = &c;
    cb.write = cb_write;
    make_cfg(&cfg);
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) == 0);

    run_to_cifsr(&sta, &c, &now);
    feed(&sta, "+CIFSR:STAIP,\"0.0.0.0\"\r\nOK\r\n", now);
    now += 10u;
    reset_tx(&c);
    net_esp_sta_loop(&sta, now);
    expect_tx(&c, "AT+CWJAP=");
    feed(&sta, "ERROR\r\n", now);
    now += 10u;
    net_esp_sta_loop(&sta, now);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_BACKOFF);
    CHECK(!has_bytes(c.tx, c.tx_len, "CIPSTART"));
    reset_tx(&c);
    net_esp_sta_loop(&sta, now + 999u);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_BACKOFF);
    net_esp_sta_loop(&sta, now + 1000u);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_PROBING);
    expect_tx(&c, "AT\r\n");
}

int main(void)
{
    test_cfg_validation();
    test_existing_ip_skips_join_and_tcp();
    test_join_then_tcp();
    test_join_fail_backoff_no_tcp();

    if (g_failed != 0u)
    {
        fprintf(stderr, "net_esp_sta: %u/%u checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("net_esp_sta: %u checks passed\n", g_checks);
    return 0;
}
