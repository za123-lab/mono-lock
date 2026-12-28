/*
 * test_net_esp_cred.c —— v0.5.0 P1：net_esp_sta“ESP 自身凭据模式”（use_esp_cred=1）主机测试。
 *
 * 覆盖配网成功/断电重启后的 STA 恢复路径（STM32 不再持有路由器口令）：
 *   - use_esp_cred=1 允许 ssid/password 为空串；无该标志时仍拒绝空 SSID（v0.4.0 行为不变）；
 *   - PROBING→CONFIGURING（含 CIPCLOSE=ERROR 容忍 + CIPSTATUS 无连接确认）→CHECKING_IP；
 *   - CIFSR 无非零 IP：按 retry_min 周期回到重查，绝不发送 AT+CWJAP（不下发口令、不入 JOINING）；
 *   - ESP 自动入网拿到 IP 后：CIPSTART 建链→CONNECT/OK→ONLINE，且全程无 CWJAP。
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
    uint32_t tx_all_len;   /* 累计发送字节数（跨 reset_tx） */
    int      ip_events;
    char     last_ip[32];
    int      tcp_events;
    int      last_tcp;
    int      saw_cwjap;
} ctx_t;

static int cb_write(void *user, const uint8_t *data, size_t len)
{
    ctx_t *c = (ctx_t *)user;
    size_t i;

    if ((c->tx_len + len) > sizeof(c->tx)) { return -1; }
    memcpy(&c->tx[c->tx_len], data, len);
    c->tx_len += len;
    c->tx_all_len += (uint32_t)len;
    for (i = 0u; (i + 6u) <= len; i++)
    {
        if (memcmp(&data[i], "CWJAP", 5u) == 0) { c->saw_cwjap = 1; }
    }
    return 0;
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

static void step(net_esp_sta_t *sta, ctx_t *c, uint32_t *now, const char *expect, const char *reply)
{
    reset_tx(c);
    net_esp_sta_loop(sta, *now);
    if (!has_bytes(c->tx, c->tx_len, expect))
    {
        fprintf(stderr, "want=[%s] got=[%.*s]\n", expect, (int)c->tx_len, (const char *)c->tx);
    }
    CHECK(has_bytes(c->tx, c->tx_len, expect));
    if (reply != NULL)
    {
        feed(sta, reply, *now);
    }
    *now += 10u;
}

static void cfg_esp_cred(net_esp_sta_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->ssid = "";
    cfg->password = "";
    cfg->gateway_host = "192.168.1.100";
    cfg->gateway_port = 4001u;
    cfg->retry_min_ms = 3000u;
    cfg->retry_max_ms = 30000u;
    cfg->use_esp_cred = 1u;
}

/* 走完 PROBING + CONFIGURING 到第一次 CIFSR 请求（CIPCLOSE 按实板空连接回 ERROR，STATUS:5 无连接）。 */
static void after_at_to_cifsr(net_esp_sta_t *sta, ctx_t *c, uint32_t *now)
{
    step(sta, c, now, "ATE0\r\n", "OK\r\n");
    step(sta, c, now, "AT+GMR\r\n", "AT version:1.2.0.0\r\nOK\r\n");
    step(sta, c, now, "AT+CWMODE=1\r\n", "OK\r\n");
    step(sta, c, now, "AT+CIPCLOSE\r\n", "ERROR\r\n");     /* 空连接：容忍并转 CIPSTATUS 确认 */
    step(sta, c, now, "AT+CIPSTATUS\r\n", "STATUS:5\r\nOK\r\n");  /* 5=未连 AP，允许继续 */
    step(sta, c, now, "AT+CIPMUX=0\r\n", "OK\r\n");
    step(sta, c, now, "AT+CIPMODE=0\r\n", "OK\r\n");
    step(sta, c, now, "AT+CIPDINFO=0\r\n", "OK\r\n");
    step(sta, c, now, "AT+CIFSR\r\n", NULL);
}

static void run_to_cifsr_newseq(net_esp_sta_t *sta, ctx_t *c, uint32_t *now)
{
    step(sta, c, now, "AT\r\n", "OK\r\n");
    after_at_to_cifsr(sta, c, now);
}

static void make_cfg(net_esp_sta_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->ssid = "lock-test-ap";
    cfg->password = "test-pass-12345678";
    cfg->gateway_host = "192.168.1.100";
    cfg->gateway_port = 4001u;
    cfg->retry_min_ms = 1000u;
    cfg->retry_max_ms = 8000u;
    cfg->use_esp_cred = 0u;
}

static void test_cfg_validation(void)
{
    net_esp_sta_t sta;
    net_esp_sta_cfg_t cfg;
    net_esp_sta_cb_t cb;

    memset(&cb, 0, sizeof(cb));
    cb.write = cb_write;

    make_cfg(&cfg);
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) == 0);
    cfg.ssid = "";
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) != 0);     /* 传统模式空 SSID 仍拒绝（v0.4.0 行为不变） */
    cfg.password = "";
    cfg.use_esp_cred = 1u;
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) == 0);     /* ESP 凭据模式允许 ssid/password 空串 */
    cfg.gateway_port = 0u;
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) != 0);
}

static void test_esp_cred_waits_without_cwjap(void)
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
    cb.on_ip = cb_ip;
    cb.on_tcp = cb_tcp;
    cfg_esp_cred(&cfg);
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) == 0);

    /* 第 1 轮：ESP 尚未自动入网（0.0.0.0）→ 不 CWJAP、不 CIPSTART，按 retry_min 进入等待 */
    run_to_cifsr_newseq(&sta, &c, &now);
    feed(&sta, "+CIFSR:STAIP,\"0.0.0.0\"\r\nOK\r\n", now);
    now += 10u;
    reset_tx(&c);
    net_esp_sta_loop(&sta, now);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_BACKOFF);
    CHECK(c.saw_cwjap == 0);
    CHECK(c.tx_len == 0u);
    CHECK(c.tcp_events == 0);

    /* 未到 retry_min_ms：保持等待，不重发、不误报已联网 */
    net_esp_sta_loop(&sta, now + 2990u);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_BACKOFF);
    CHECK(c.tx_len == 0u);

    /* 到期后重新探测（AT→…→CIFSR）；本轮 ESP 已自动入网拿到 IP */
    now += 3000u;
    step(&sta, &c, &now, "AT\r\n", "OK\r\n");
    step(&sta, &c, &now, "ATE0\r\n", "OK\r\n");
    step(&sta, &c, &now, "AT+GMR\r\n", "AT version:1.2.0.0\r\nOK\r\n");
    step(&sta, &c, &now, "AT+CWMODE=1\r\n", "OK\r\n");
    step(&sta, &c, &now, "AT+CIPCLOSE\r\n", "ERROR\r\n");
    step(&sta, &c, &now, "AT+CIPSTATUS\r\n", "STATUS:2\r\nOK\r\n");
    step(&sta, &c, &now, "AT+CIPMUX=0\r\n", "OK\r\n");
    step(&sta, &c, &now, "AT+CIPMODE=0\r\n", "OK\r\n");
    step(&sta, &c, &now, "AT+CIPDINFO=0\r\n", "OK\r\n");
    step(&sta, &c, &now, "AT+CIFSR\r\n", NULL);
    feed(&sta, "+CIFSR:STAIP,\"192.168.1.88\"\r\nOK\r\n", now);
    now += 10u;

    reset_tx(&c);
    net_esp_sta_loop(&sta, now);
    CHECK(has_bytes(c.tx, c.tx_len, "AT+CIPSTART=\"TCP\",\"192.168.1.100\",4001\r\n"));
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_TCP);
    CHECK(c.ip_events == 1 && strcmp(c.last_ip, "192.168.1.88") == 0);
    CHECK(c.saw_cwjap == 0);

    feed(&sta, "CONNECT\r\n\r\nOK\r\n", now);
    now += 10u;
    net_esp_sta_loop(&sta, now);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_ONLINE);
    CHECK(c.tcp_events == 1 && c.last_tcp == 1);
    CHECK(c.saw_cwjap == 0);
}

/* 换网后断电重启（无 EEPROM 确认时）：本地配置模式先给 ESP Flash 自动入网 2 次宽限，失败再回退本地 CWJAP。 */
static void test_grace_then_fallback_local_cwjap(void)
{
    net_esp_sta_t sta;
    net_esp_sta_cfg_t cfg;
    net_esp_sta_cb_t cb;
    ctx_t c;
    uint32_t now = 100u;
    int cyc;

    memset(&c, 0, sizeof(c));
    memset(&cb, 0, sizeof(cb));
    cb.user = &c;
    cb.write = cb_write;
    make_cfg(&cfg);
    cfg.esp_grace_retries = 2u;
    CHECK(net_esp_sta_init(&sta, &cfg, &cb) == 0);

    run_to_cifsr_newseq(&sta, &c, &now);
    feed(&sta, "+CIFSR:STAIP,\"0.0.0.0\"\r\nOK\r\n", now);
    now += 10u;
    /* 宽限第 1 次：不 CWJAP，等待 retry_min */
    reset_tx(&c);
    net_esp_sta_loop(&sta, now);
    CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_BACKOFF);
    CHECK(c.saw_cwjap == 0 && c.tx_len == 0u);

    for (cyc = 0; cyc < 2; cyc++)
    {
        now += 1000u;
        step(&sta, &c, &now, "AT\r\n", "OK\r\n");
        after_at_to_cifsr(&sta, &c, &now);
        feed(&sta, "+CIFSR:STAIP,\"0.0.0.0\"\r\nOK\r\n", now);
        now += 10u;
        reset_tx(&c);
        net_esp_sta_loop(&sta, now);
        if (cyc == 0)
        {
            /* 宽限第 2 次：仍不 CWJAP */
            CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_BACKOFF);
            CHECK(c.saw_cwjap == 0 && c.tx_len == 0u);
        }
        else
        {
            /* 宽限用完：回退本地配置下发 CWJAP（原有网络恢复） */
            CHECK(net_esp_sta_state(&sta) == NET_ESP_STA_JOINING);
            CHECK(has_bytes(c.tx, c.tx_len, "AT+CWJAP=\"lock-test-ap\",\"test-pass-12345678\"\r\n"));
        }
    }
}

int main(void)
{
    test_cfg_validation();
    test_esp_cred_waits_without_cwjap();
    test_grace_then_fallback_local_cwjap();

    if (g_failed != 0u)
    {
        fprintf(stderr, "net_esp_cred: %u/%u checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("net_esp_cred: %u checks passed\n", g_checks);
    return 0;
}
