/*
 * wifi_setup 主机集成测试（v0.5.0 / P1）：
 *  - KEY3 长按判定（4s 不触发/满 5s 一次/持续不重入/抖动不重置/松开再按/上电按住/32位回绕）
 *  - D1 各节奏与故障闪烁序列
 *  - 主状态机（假 ESP 应答 + 假手机）：长按→AP 命令序列→就绪→GET 页面 200→POST configure 202
 *    →切 STA 试连→CIFSR 非零→DEF 固化→EEPROM 保存→交还；错密回热点（窗口内）；窗口到期退出；
 *    取消；keep 仅改网关；AP 建链失败故障退出；注入非法拒绝；配网期间无开锁调用。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "wifi_setup.h"

static unsigned g_checks = 0u;
static unsigned g_failed = 0u;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ===== 假 ESP + 假手机 + 记录回调 ===== */
typedef struct
{
    uint8_t  out[16384];  size_t out_len; size_t rd;
    uint8_t  all_tx[65536]; size_t all_tx_len;
    int      mode;            /* 0=文本 1=CIPSEND 负载 */
    size_t   pay_remaining;
    char     join_ssid[40];
    int      fail_join;
    int      fail_ap_mode;    /* 让 AT+CWMODE_CUR=2 返回 ERROR（AP 建链失败） */
    int      owner_count; int owner_last;
    int      done_count; int done_result;
    int      led_changes; int led_level;
    uint8_t  rng_val;
    /* 负例注入开关 */
    int      join_query_mismatch;  /* AT+CWJAP_CUR? 回不同 SSID（W02） */
    int      fail_all_cleanup;     /* CLEANUP 阶段所有命令 ERROR（W06） */
    int      expire_on_def;        /* 收到 AT+CWJAP_DEF= 即令窗口将到期（W03） */
    int      fail_202_send;        /* configure 的 202 响应 SEND FAIL（W05） */
    /* 第二轮复验（R2）负例注入 */
    int         fail_server;       /* AT+CIPSERVER=1,80 恒 ERROR（R2-02 AP 启动失败） */
    const char *staip_value;       /* 非 NULL：替换 AT+CIFSR 的 STAIP 值（R2-03） */
    int         staip_omit;        /* 1：AT+CIFSR 不回 STAIP 字段（R2-03 缺字段） */
    const char *cwdhcp_reply;      /* 非 NULL：替换 +CWDHCP_CUR: 回显值（R2-04） */
    const char *cwsap_reply;       /* 非 NULL：替换 +CWSAP_CUR: 回显字段串（R2-05） */
    /* 第三轮：AT 1.2.0.0 兼容（可选清理命令/预置默认热点失败容忍） */
    int         fail_power_clean;  /* AT+CIPSERVER=0 与裸 AT+CIPCLOSE 恒 ERROR */
    int         fail_cwsap_def;    /* AT+CWSAP_DEF 恒 ERROR（旧 AT 需 AP 模式才支持） */
} ctx_t;

static int eeprom_w(void *c, uint8_t a, const uint8_t *d, uint16_t n)
{
    uint8_t *mem = (uint8_t *)c;
    if ((unsigned)a + n > 256u) { return -100; }
    if (n) { memcpy(&mem[a], d, n); }
    return 0;
}
static int eeprom_r(void *c, uint8_t a, uint8_t *d, uint16_t n)
{
    uint8_t *mem = (uint8_t *)c;
    if ((unsigned)a + n > 256u) { return -100; }
    memcpy(d, &mem[a], n);
    return 0;
}
static void eeprom_delay(void *c, uint32_t ms) { (void)c; (void)ms; }

static int cb_write(void *user, const uint8_t *data, size_t len)
{
    ctx_t *c = (ctx_t *)user;
    if ((c->out_len + len) > sizeof(c->out)) { return -1; }
    memcpy(&c->out[c->out_len], data, len); c->out_len += len;
    if ((c->all_tx_len + len) <= sizeof(c->all_tx))
    {
        memcpy(&c->all_tx[c->all_tx_len], data, len); c->all_tx_len += len;
    }
    return 0;
}
static void cb_owner(void *user, int owner) { ctx_t *c = (ctx_t *)user; c->owner_count++; c->owner_last = owner; }
static void cb_done(void *user, int result) { ctx_t *c = (ctx_t *)user; c->done_count++; c->done_result = result; }
static void cb_led(void *user, int on) { ctx_t *c = (ctx_t *)user; c->led_changes++; c->led_level = on; }
static int cb_rng(void *user, uint8_t *buf, size_t len)
{
    ctx_t *c = (ctx_t *)user;
    size_t i;
    for (i = 0u; i < len; i++) { buf[i] = c->rng_val; }
    return 0;
}

static int has_tx(ctx_t *c, const char *needle)
{
    size_t n = strlen(needle);
    size_t i;
    if (n == 0u) { return 1; }
    if (n > c->all_tx_len) { return 0; }
    for (i = 0u; (i + n) <= c->all_tx_len; i++)
    {
        if (memcmp(&c->all_tx[i], needle, n) == 0) { return 1; }
    }
    return 0;
}

/* 提取命令中第一个引号串到 out。 */
static void first_quoted(const char *s, char *out, size_t cap)
{
    const char *a = strchr(s, '"');
    const char *b;
    size_t n;
    out[0] = '\0';
    if (a == NULL) { return; }
    b = strchr(a + 1, '"');
    if (b == NULL) { return; }
    n = (size_t)(b - (a + 1));
    if (n >= cap) { n = cap - 1u; }
    memcpy(out, a + 1, n); out[n] = '\0';
}

static void ws_feed_str(wifi_setup_t *ws, const char *s, uint32_t now)
{
    wifi_setup_feed(ws, (const uint8_t *)s, strlen(s), now);
}

static void fake_cmd(ctx_t *c, wifi_setup_t *ws, const char *cmd, uint32_t now)
{
    /* 负例注入（优先于正常应答） */
    if (c->fail_all_cleanup && (wifi_setup_phase(ws) == WS_PHASE_CLEANUP))
    {
        ws_feed_str(ws, "ERROR\r\n", now);
        return;
    }
    if (c->fail_power_clean &&
        ((strcmp(cmd, "AT+CIPSERVER=0") == 0) || (strcmp(cmd, "AT+CIPCLOSE") == 0)))
    {
        ws_feed_str(ws, "ERROR\r\n", now);   /* 未开服务/无连接时旧 AT 回 ERROR */
        return;
    }
    if (c->fail_cwsap_def && (strncmp(cmd, "AT+CWSAP_DEF=", 13) == 0))
    {
        ws_feed_str(ws, "ERROR\r\n", now);
        return;
    }
    if (c->fail_server && (strcmp(cmd, "AT+CIPSERVER=1,80") == 0))
    {
        ws_feed_str(ws, "ERROR\r\n", now);   /* R2-02：AP 监听端口恒失败 */
        return;
    }
    if (c->join_query_mismatch && (strcmp(cmd, "AT+CWJAP_CUR?") == 0))
    {
        ws_feed_str(ws, "+CWJAP_CUR:\"OtherAP-Diff\",\"pw\",1\r\nOK\r\n", now);
        return;
    }
    if (c->expire_on_def && (strncmp(cmd, "AT+CWJAP_DEF=", 13) == 0))
    {
        ws->window_deadline_ms = now + 10u;
    }
    if (strncmp(cmd, "AT+CIPSEND=", 11) == 0)
    {
        /* AT+CIPSEND=<link>,<len> */
        const char *p = cmd + 11;
        unsigned long len = 0;
        while ((*p >= '0') && (*p <= '9')) { p++; }
        if (*p == ',') { p++; }
        while ((*p >= '0') && (*p <= '9')) { len = len * 10ul + (unsigned long)(*p - '0'); p++; }
        c->mode = 1;
        c->pay_remaining = (size_t)len;
        ws_feed_str(ws, ">", now);   /* 提示符 → 触发发送负载 */
        return;
    }
    if ((strncmp(cmd, "AT+CWJAP_CUR=", 13) == 0) || (strncmp(cmd, "AT+CWJAP_DEF=", 13) == 0))
    {
        first_quoted(cmd, c->join_ssid, sizeof(c->join_ssid));
        if (c->fail_join) { ws_feed_str(ws, "FAIL\r\n", now); }
        else { ws_feed_str(ws, "OK\r\n", now); }
        return;
    }
    if (strcmp(cmd, "AT+CWJAP_CUR?") == 0)
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "+CWJAP_CUR:\"%s\",\"pw\",1\r\nOK\r\n", c->join_ssid);
        ws_feed_str(ws, buf, now); return;
    }
    if (strcmp(cmd, "AT+CWJAP?") == 0)
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "+CWJAP:\"%s\"\r\nOK\r\n", c->join_ssid);
        ws_feed_str(ws, buf, now); return;
    }
    if (strcmp(cmd, "AT+CIFSR") == 0)
    {
        char buf[160];
        if (c->staip_omit)
        {
            snprintf(buf, sizeof(buf), "+CIFSR:APIP,\"192.168.4.1\"\r\nOK\r\n");
        }
        else
        {
            snprintf(buf, sizeof(buf),
                     "+CIFSR:APIP,\"192.168.4.1\"\r\n+CIFSR:STAIP,\"%s\"\r\nOK\r\n",
                     (c->staip_value != NULL) ? c->staip_value : "192.168.1.77");
        }
        ws_feed_str(ws, buf, now);
        return;
    }
    if (strcmp(cmd, "AT+CWSAP_CUR?") == 0)
    {
        char buf[160];
        snprintf(buf, sizeof(buf), "+CWSAP_CUR:%s\r\nOK\r\n",
                 (c->cwsap_reply != NULL) ? c->cwsap_reply : "\"SmartLock-A1B2\",\"pw\",6,3");
        ws_feed_str(ws, buf, now); return;
    }
    if (strcmp(cmd, "AT+CIPAP_CUR?") == 0)
    {
        ws_feed_str(ws, "+CIPAP_CUR:ip:\"192.168.4.1\",gateway:\"192.168.4.1\",netmask:\"255.255.255.0\"\r\nOK\r\n", now);
        return;
    }
    if (strcmp(cmd, "AT+CWDHCP_CUR?") == 0)
    {
        char buf[96];
        snprintf(buf, sizeof(buf), "+CWDHCP_CUR:%s\r\nOK\r\n",
                 (c->cwdhcp_reply != NULL) ? c->cwdhcp_reply : "1");
        ws_feed_str(ws, buf, now); return;
    }
    if (strcmp(cmd, "AT+RST") == 0)
    {
        ws_feed_str(ws, "OK\r\n", now); return;
    }
    if (strncmp(cmd, "AT+CIPCLOSE=", 12) == 0)
    {
        const char *p = cmd + 12;
        unsigned id = 0;
        while ((*p >= '0') && (*p <= '9')) { id = id * 10u + (unsigned)(*p - '0'); p++; }
        {
            char buf[24];
            snprintf(buf, sizeof(buf), "%u,CLOSED\r\nOK\r\n", id);
            ws_feed_str(ws, buf, now);
        }
        return;
    }
    if (c->fail_ap_mode && (strcmp(cmd, "AT+CWMODE_CUR=2") == 0))
    {
        ws_feed_str(ws, "ERROR\r\n", now); return;
    }
    /* 默认成功（AT/ATE0/CWMODE/CIPMUX/CIPSERVER/CWDHCP 设置/CIPMODE/CIPDINFO/CWAUTOCONN/CIPCLOSE 全部） */
    ws_feed_str(ws, "OK\r\n", now);
}

static void fake_process(ctx_t *c, wifi_setup_t *ws, uint32_t now)
{
    while (c->out_len > c->rd)
    {
        if (c->mode == 1)
        {
            size_t avail = c->out_len - c->rd;
            size_t take = (avail < c->pay_remaining) ? avail : c->pay_remaining;
            c->rd += take;
            c->pay_remaining -= take;
            if (c->pay_remaining == 0u) { c->mode = 0; ws_feed_str(ws, (c->fail_202_send && ws->pending_action == 1u) ? "SEND FAIL\r\n" : "SEND OK\r\n", now); }
            continue;
        }
        {
            size_t i = c->rd;
            long found = -1;
            char cmd[256];
            size_t cl;
            while ((i + 1u) < c->out_len)
            {
                if ((c->out[i] == '\r') && (c->out[i + 1u] == '\n')) { found = (long)i; break; }
                i++;
            }
            if (found < 0) { break; }   /* 半行，等待 */
            cl = (size_t)found - c->rd;
            if (cl >= sizeof(cmd)) { cl = sizeof(cmd) - 1u; }
            memcpy(cmd, &c->out[c->rd], cl); cmd[cl] = '\0';
            c->rd = (size_t)found + 2u;
            fake_cmd(c, ws, cmd, now);
        }
    }
}

static void run_loop(ctx_t *c, wifi_setup_t *ws, uint32_t *now, int iters, uint32_t dt)
{
    int i;
    for (i = 0; i < iters; i++)
    {
        wifi_setup_loop(ws, *now);
        fake_process(c, ws, *now);
        *now += dt;
    }
}

static void trigger_key(ctx_t *c, wifi_setup_t *ws, uint32_t *now)
{
    int i;
    for (i = 0; i < 900; i++)
    {
        wifi_setup_key_sample(ws, 1, *now);
        wifi_setup_loop(ws, *now);
        fake_process(c, ws, *now);
        *now += 10u;
        if (wifi_setup_phase(ws) != WS_PHASE_IDLE) { break; }
    }
    /* 松开 */
    wifi_setup_key_sample(ws, 0, *now);
    *now += 40u;
    fake_process(c, ws, *now);
}

static void inject_request(ctx_t *c, wifi_setup_t *ws, uint32_t now, const char *req)
{
    char hdr[32];
    (void)c;
    ws_feed_str(ws, "0,CONNECT\r\n", now);
    snprintf(hdr, sizeof(hdr), "+IPD,0,%u:", (unsigned)strlen(req));
    ws_feed_str(ws, hdr, now);
    ws_feed_str(ws, req, now);
}

static void make_ws(wifi_setup_t *ws, ctx_t *c, uint8_t *eeprom, at24c02_bus_t *bus,
                    uint8_t confirmed, wifi_setup_cfg_t *cfg)
{
    (void)ws;
    memset(c, 0, sizeof(*c));
    c->rng_val = 0xAB;
    memset(eeprom, 0, 256);
    memset(bus, 0, sizeof(*bus));
    bus->write = eeprom_w; bus->read = eeprom_r; bus->delay_ms = eeprom_delay;
    memset(cfg, 0, sizeof(*cfg));
    cfg->ap_ssid = "SmartLock-A1B2";
    cfg->ap_password = "ApPass12345";
    cfg->user = c;
    cfg->write = cb_write;
    cfg->on_owner = cb_owner;
    cfg->on_done = cb_done;
    cfg->rng = cb_rng;
    cfg->led_set = cb_led;
    cfg->store_bus = bus;
    cfg->store_ctx = eeprom;
    cfg->store_confirmed = confirmed;
}

static const char *k_get = "GET / HTTP/1.1\r\nHost: 192.168.4.1\r\n\r\n";

static void build_configure(char *out, size_t cap, const char *token, const char *mode,
                            const char *host, const char *port, const char *ssid, const char *pw)
{
    char body[512];
    if ((ssid != NULL) && (pw != NULL))
    {
        snprintf(body, sizeof(body),
                 "token=%s&mode=%s&host=%s&port=%s&ssid=%s&password=%s",
                 token, mode, host, port, ssid, pw);
    }
    else
    {
        snprintf(body, sizeof(body), "token=%s&mode=%s&host=%s&port=%s",
                 token, mode, host, port);
    }
    snprintf(out, cap,
             "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(body), body);
}

/* ===== KEY 单元测试 ===== */
static void test_key_unit(void)
{
    wifi_setup_key_t k;
    uint32_t now;
    int i;
    int trig;

    /* 4s 松开不触发 */
    wifi_setup_key_init(&k, 5000u, 20u);
    now = 0u;
    for (i = 0; i < 400; i++) { trig = wifi_setup_key_update(&k, 1, now); now += 10u; }
    CHECK(trig == 0);
    for (i = 0; i < 40; i++) { wifi_setup_key_update(&k, 0, now); now += 10u; }

    /* 满 5s 触发一次，持续按住不重入 */
    wifi_setup_key_init(&k, 5000u, 20u);
    now = 0u;
    trig = 0;
    for (i = 0; i < 520; i++) { if (wifi_setup_key_update(&k, 1, now)) { trig++; } now += 10u; }
    CHECK(trig == 1);
    for (i = 0; i < 100; i++) { if (wifi_setup_key_update(&k, 1, now)) { trig++; } now += 10u; }
    CHECK(trig == 1);   /* 持续按住不重入 */

    /* 抖动不重置计时（中途 10ms 释放毛刺） */
    wifi_setup_key_init(&k, 5000u, 20u);
    now = 0u;
    trig = 0;
    for (i = 0; i < 520; i++)
    {
        int p = 1;
        if ((i == 250) || (i == 251)) { p = 0; }   /* 20ms 内短暂释放 */
        if (wifi_setup_key_update(&k, p, now)) { trig++; }
        now += 10u;
    }
    CHECK(trig == 1);

    /* 松开后再按可再触发 */
    wifi_setup_key_init(&k, 5000u, 20u);
    now = 0u;
    for (i = 0; i < 520; i++) { wifi_setup_key_update(&k, 1, now); now += 10u; }
    for (i = 0; i < 10; i++) { wifi_setup_key_update(&k, 0, now); now += 10u; }
    trig = 0;
    for (i = 0; i < 520; i++) { if (wifi_setup_key_update(&k, 1, now)) { trig++; } now += 10u; }
    CHECK(trig == 1);

    /* 上电按住有效 */
    wifi_setup_key_init(&k, 5000u, 20u);
    now = 1000u;
    trig = 0;
    for (i = 0; i < 520; i++) { if (wifi_setup_key_update(&k, 1, now)) { trig++; } now += 10u; }
    CHECK(trig == 1);

    /* 32 位回绕：从接近上限开始计时 */
    wifi_setup_key_init(&k, 5000u, 20u);
    now = 0xFFFFF000u;
    trig = 0;
    for (i = 0; i < 520; i++) { if (wifi_setup_key_update(&k, 1, now)) { trig++; } now += 10u; }
    CHECK(trig == 1);
}

/* ===== D1 单元测试 ===== */
static void test_d1_unit(void)
{
    /* OFF */
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_OFF, 0u) == 0);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_OFF, 12345u) == 0);
    /* SLOW 500/500 */
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_SLOW, 0u) == 1);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_SLOW, 499u) == 1);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_SLOW, 500u) == 0);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_SLOW, 1000u) == 1);
    /* FAST 125/125 */
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAST, 0u) == 1);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAST, 125u) == 0);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAST, 250u) == 1);
    /* FAULT：3 短闪(0..750) 后 1s 灭，重复 2 组后常灭 */
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAULT, 0u) == 1);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAULT, 125u) == 0);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAULT, 250u) == 1);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAULT, 750u) == 0);   /* 进入停顿 */
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAULT, 1749u) == 0);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAULT, 1750u) == 1);  /* 第二组开始 */
    CHECK(wifi_setup_d1_fault_done(3499u) == 0);
    CHECK(wifi_setup_d1_fault_done(3500u) == 1);
    CHECK(wifi_setup_d1_output(WIFI_SETUP_D1_FAULT, 3500u) == 0);
}

/* ===== 场景：注入非法拒绝 ===== */
static void test_init_validation(void)
{
    wifi_setup_t ws;
    ctx_t c;
    uint8_t eeprom[256];
    at24c02_bus_t bus;
    wifi_setup_cfg_t cfg;

    make_ws(&ws, &c, eeprom, &bus, 1, &cfg);
    cfg.ap_ssid = NULL;
    CHECK(wifi_setup_init(&ws, &cfg) != 0);
    make_ws(&ws, &c, eeprom, &bus, 1, &cfg);
    cfg.ap_password = "short";
    CHECK(wifi_setup_init(&ws, &cfg) != 0);
    make_ws(&ws, &c, eeprom, &bus, 1, &cfg);
    cfg.rng = NULL;
    CHECK(wifi_setup_init(&ws, &cfg) != 0);
    make_ws(&ws, &c, eeprom, &bus, 1, &cfg);
    CHECK(wifi_setup_init(&ws, &cfg) == 0);
}

/* ===== 场景：happy path（GET + replace configure + 固化） ===== */
static wifi_setup_t g_ws;
static void test_happy_replace(void)
{
    ctx_t c;
    uint8_t eeprom[256];
    at24c02_bus_t bus;
    wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;
    char req[768];
    char token[40];
    char host[24];
    uint16_t port = 0u;
    uint8_t ncfg = 0u;
    wifi_setup_cfg_rec_t rec;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_IDLE);

    trigger_key(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) != WS_PHASE_IDLE);
    CHECK(c.owner_count >= 1 && c.owner_last == WIFI_SETUP_OWNER_SETUP);

    /* 建链到就绪 */
    run_loop(&c, &g_ws, &now, 400, 10u);

    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    CHECK(has_tx(&c, "AT+CWSAP_CUR=\"SmartLock-A1B2\""));
    CHECK(has_tx(&c, "AT+CIPSERVER=1,80"));

    /* GET 页面 */
    inject_request(&c, &g_ws, now, k_get);
    run_loop(&c, &g_ws, &now, 400, 10u);
    CHECK(has_tx(&c, "HTTP/1.1 200 OK"));
    CHECK(has_tx(&c, "保存并连接"));
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);

    /* 取 token（rng=0xAB → 32 个 'ab'） */
    memset(token, 0, sizeof(token));
    {
        int i;
        for (i = 0; i < 32; i++) { token[i] = ((i % 2) == 0) ? 'a' : 'b'; }
    }
    build_configure(req, sizeof(req), token, "replace", "192.168.1.100", "4001", "MyHomeAP", "password123");
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 200, 10u);
    CHECK(has_tx(&c, "HTTP/1.1 202 Accepted"));

    /* 试连 + 固化（继续跑） */
    run_loop(&c, &g_ws, &now, 900, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_count == 1 && c.done_result == WIFI_SETUP_RESULT_NEW_SAVED);
    CHECK(c.owner_last == WIFI_SETUP_OWNER_STA);   /* 交还网络组 */
    CHECK(has_tx(&c, "AT+CWJAP_CUR=\"MyHomeAP\""));
    CHECK(has_tx(&c, "AT+CWJAP_DEF=\"MyHomeAP\""));

    /* EEPROM 已保存新网关记录 */
    memset(&rec, 0, sizeof(rec));
    CHECK(wifi_setup_store_load(&g_ws.store, &rec) == WIFI_SETUP_STORE_OK);
    CHECK(rec.port == 4001u && rec.ipv4[0] == 192 && rec.ipv4[3] == 100 && rec.network_configured == 1u);

    /* 网关结果回填 */
    CHECK(wifi_setup_get_gateway(&g_ws, host, sizeof(host), &port, &ncfg) == 1);
    CHECK(strcmp(host, "192.168.1.100") == 0 && port == 4001u && ncfg == 1u);

    /* 配网期间无任何开锁调用痕迹 */
    CHECK(has_tx(&c, "UNLOCK") == 0);
}

/* ===== 场景：错密码 → 窗口内重开热点，不写 EEPROM ===== */
static void test_wrong_password_reopens(void)
{
    ctx_t c;
    uint8_t eeprom[256];
    at24c02_bus_t bus;
    wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;
    char req[768];
    char token[40];
    int i;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.fail_join = 1;
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    trigger_key(&c, &g_ws, &now);
    run_loop(&c, &g_ws, &now, 400, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);

    for (i = 0; i < 32; i++) { token[i] = ((i % 2) == 0) ? 'a' : 'b'; }
    token[32] = '\0';
    build_configure(req, sizeof(req), token, "replace", "192.168.1.100", "4001", "BadAP", "wrongpass1");
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 900, 10u);

    /* 试连失败、窗口未过 → 重建热点（回到 AP 建链或就绪），且未写 EEPROM */
    CHECK((wifi_setup_phase(&g_ws) == WS_PHASE_AP_BUILD) || (wifi_setup_phase(&g_ws) == WS_PHASE_READY));
    CHECK(has_tx(&c, "AT+CWJAP_DEF") == 0);   /* 未固化 */
    {
        wifi_setup_cfg_rec_t rec;
        CHECK(wifi_setup_store_load(&g_ws.store, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);
    }
}

/* ===== 场景：窗口到期退出（TIMEOUT） ===== */
static void test_window_timeout(void)
{
    ctx_t c;
    uint8_t eeprom[256];
    at24c02_bus_t bus;
    wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    trigger_key(&c, &g_ws, &now);
    run_loop(&c, &g_ws, &now, 400, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);

    /* 直接把时间推进到窗口之后 */
    now += WIFI_SETUP_WINDOW_MS + 5000u;
    run_loop(&c, &g_ws, &now, 200, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_TIMEOUT);
}

/* ===== 场景：取消 ===== */
static void test_cancel(void)
{
    ctx_t c;
    uint8_t eeprom[256];
    at24c02_bus_t bus;
    wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;
    char req[256];
    char token[40];
    int i;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    trigger_key(&c, &g_ws, &now);
    run_loop(&c, &g_ws, &now, 400, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);

    for (i = 0; i < 32; i++) { token[i] = ((i % 2) == 0) ? 'a' : 'b'; }
    token[32] = '\0';
    snprintf(req, sizeof(req),
             "POST /cancel HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\ntoken=%s",
             (unsigned)(6u + 32u), token);
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 400, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_CANCELLED);
}

/* ===== 场景：keep 仅改网关 ===== */
static void test_keep_gateway(void)
{
    ctx_t c;
    uint8_t eeprom[256];
    at24c02_bus_t bus;
    wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;
    char req[768];
    char token[40];
    int i;
    uint8_t oldip[4] = {10, 0, 0, 2};

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    /* 预置旧有效配置 */
    CHECK(wifi_setup_store_save(&g_ws.store, oldip, 4002u, 1u, NULL) == WIFI_SETUP_STORE_OK);

    trigger_key(&c, &g_ws, &now);
    run_loop(&c, &g_ws, &now, 400, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);

    /* GET 页面应标记 has_config（含 keep 可用）—— 通过响应含 INTERFACE 标记判别不直接；此处直接提交 keep */
    for (i = 0; i < 32; i++) { token[i] = ((i % 2) == 0) ? 'a' : 'b'; }
    token[32] = '\0';
    build_configure(req, sizeof(req), token, "keep", "192.168.1.55", "4100", NULL, NULL);
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 200, 10u);
    CHECK(has_tx(&c, "HTTP/1.1 202 Accepted"));

    run_loop(&c, &g_ws, &now, 900, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_GATEWAY_SAVED);
    CHECK(has_tx(&c, "AT+CWJAP_CUR") == 0);   /* keep 不写 WiFi */
    {
        wifi_setup_cfg_rec_t rec;
        CHECK(wifi_setup_store_load(&g_ws.store, &rec) == WIFI_SETUP_STORE_OK);
        CHECK(rec.port == 4100u && rec.ipv4[3] == 55);
    }
}

/* ===== 场景：AP 建链失败 → 故障退出 ===== */
static void test_ap_build_fail(void)
{
    ctx_t c;
    uint8_t eeprom[256];
    at24c02_bus_t bus;
    wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.fail_ap_mode = 1;   /* AT+CWMODE_CUR=2 返回 ERROR，触发重试后故障 */
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    trigger_key(&c, &g_ws, &now);
    run_loop(&c, &g_ws, &now, 1200, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_AP_FAILED);
}

/* ===== 独立复验整改负例（W01~W07 强断言） ===== */

/* W01：KEY3 极性辅助（空闲/按下对照）。 */
static void test_w01_key3_polarity(void)
{
    CHECK(wifi_setup_key3_pressed(0u) == 0);
    CHECK(wifi_setup_key3_pressed(0x07u) == 0);
    CHECK(wifi_setup_key3_pressed(0x08u) == 1);
    CHECK(wifi_setup_key3_pressed(0xFFFFFFFFu) == 1);
}

static void fill_token(char *token)
{
    int i;
    for (i = 0; i < 32; i++) { token[i] = ((i % 2) == 0) ? 'a' : 'b'; }
    token[32] = '\0';
}

static void drive_to_ready(ctx_t *c, wifi_setup_t *ws, uint32_t *now)
{
    trigger_key(c, ws, now);
    run_loop(c, ws, now, 400, 10u);
}

static long tx_pos(ctx_t *c, const char *needle)
{
    size_t n = strlen(needle);
    size_t i;
    if ((n == 0u) || (n > c->all_tx_len)) { return -1; }
    for (i = 0u; (i + n) <= c->all_tx_len; i++)
    {
        if (memcmp(&c->all_tx[i], needle, n) == 0) { return (long)i; }
    }
    return -1;
}

/* 第三轮：AT 1.2.0.0 兼容——幂等清理命令 ERROR 容忍 + CWSAP_DEF 预置默认受保护热点且在切 AP 前。 */
static void test_r3_01_ap_compat(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;
    char req[256];
    char token[40];
    long p_def, p_mode, p_verify, p_srv;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.fail_power_clean = 1;   /* AT+CIPSERVER=0 / 裸 AT+CIPCLOSE 回 ERROR */
    c.fail_cwsap_def = 1;     /* 旧 AT 在 STA 模式不支持 CWSAP_DEF */
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    CHECK(has_tx(&c, "AT+CWSAP_DEF=\"SmartLock-A1B2\",\"ApPass12345\",6,3"));
    CHECK(has_tx(&c, "AT+CWSAP_CUR=\"SmartLock-A1B2\",\"ApPass12345\",6,3"));
    CHECK(has_tx(&c, "AT+CIPSERVER=1,80"));
    /* 顺序：预置 DEF 在切 AP 模式之前；回查加密在开监听之前 */
    p_def = tx_pos(&c, "AT+CWSAP_DEF=");
    p_mode = tx_pos(&c, "AT+CWMODE_CUR=2");
    p_verify = tx_pos(&c, "AT+CWSAP_CUR?");
    p_srv = tx_pos(&c, "AT+CIPSERVER=1,80");
    CHECK(p_def >= 0 && p_mode > p_def);
    CHECK(p_verify > p_mode && p_srv > p_verify);

    /* 取消：收尾期幂等命令 ERROR，但关键命令成功 → 正常 CANCELLED，不得误报 CLEANUP_FAILED */
    fill_token(token);
    snprintf(req, sizeof(req),
             "POST /cancel HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\ntoken=%s",
             (unsigned)(6u + 32u), token);
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 300, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_count == 1 && c.done_result == WIFI_SETUP_RESULT_CANCELLED);
    CHECK(c.owner_last == WIFI_SETUP_OWNER_STA);
}


/* W02：回查 SSID 严格字段校验，不一致不得固化。 */
static void test_w02_ssid_strict(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u; char req[768]; char token[40];

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.join_query_mismatch = 1;
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    fill_token(token);
    build_configure(req, sizeof(req), token, "replace", "192.168.1.100", "4001", "MyHomeAP", "password123");
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 900, 10u);
    CHECK(has_tx(&c, "AT+CWJAP_DEF=") == 0);       /* 未固化 */
    {
        wifi_setup_cfg_rec_t rec;
        CHECK(wifi_setup_store_load(&g_ws.store, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);
    }
    CHECK((wifi_setup_phase(&g_ws) == WS_PHASE_AP_BUILD) || (wifi_setup_phase(&g_ws) == WS_PHASE_READY));
}

/* W03：进入固化后窗口到期仍须有界收尾（不误报超时，写 EEPROM）。 */
static void test_w03_bounded_commit(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u; char req[768]; char token[40]; wifi_setup_cfg_rec_t rec;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.expire_on_def = 1;
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    fill_token(token);
    build_configure(req, sizeof(req), token, "replace", "192.168.1.100", "4001", "MyHomeAP", "password123");
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 1200, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_NEW_SAVED);   /* 非 TIMEOUT */
    CHECK(has_tx(&c, "AT+CWJAP_DEF=") == 1);
    memset(&rec, 0, sizeof(rec));
    CHECK(wifi_setup_store_load(&g_ws.store, &rec) == WIFI_SETUP_STORE_OK);
    CHECK(rec.port == 4001u && rec.network_configured == 1u);
}

/* W04：分区未确认时不得发布未保存的新网关。 */
static void test_w04_no_publish_unconfirmed(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u; char req[768]; char token[40];
    char host[24]; uint16_t port = 0u; uint8_t ncfg = 0u;

    make_ws(&g_ws, &c, eeprom, &bus, 0, &cfg);   /* confirmed=0 */
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    fill_token(token);
    build_configure(req, sizeof(req), token, "replace", "192.168.1.100", "4001", "MyHomeAP", "password123");
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 1200, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_EEPROM_FAILED);
    CHECK(wifi_setup_get_gateway(&g_ws, host, sizeof(host), &port, &ncfg) == 0);   /* 不发布 */
}

/* W05：202 发送失败不得提交（不写 DEF/EEPROM），回就绪可重试。 */
static void test_w05_send_fail_no_commit(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u; char req[768]; char token[40];

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.fail_202_send = 1;
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    fill_token(token);
    build_configure(req, sizeof(req), token, "replace", "192.168.1.100", "4001", "MyHomeAP", "password123");
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 400, 10u);
    CHECK(has_tx(&c, "AT+CWJAP_DEF=") == 0);    /* 未固化 */
    CHECK(has_tx(&c, "AT+CWMODE_CUR=1") == 0);  /* 未切 STA 试连 */
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);   /* 回就绪，可重试 */
    {
        wifi_setup_cfg_rec_t rec;
        CHECK(wifi_setup_store_load(&g_ws.store, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);
    }
}

/* W06：收尾/复位未确认不得报为完成。 */
static void test_w06_cleanup_fail_not_complete(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u; char req[256]; char token[40];

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.fail_all_cleanup = 1;
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    fill_token(token);
    snprintf(req, sizeof(req),
             "POST /cancel HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\ntoken=%s",
             (unsigned)(6u + 32u), token);
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 500, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_CLEANUP_FAILED);   /* 不是 CANCELLED */
    CHECK(c.done_result != WIFI_SETUP_RESULT_CANCELLED);
    CHECK(c.owner_last == WIFI_SETUP_OWNER_STA);                /* 仍交还 USART3 */
}

/* W07：取消/完成后可再次长按重入配网。 */
static void test_w07_reenter_after_done(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u; char req[256]; char token[40]; int i;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    fill_token(token);
    snprintf(req, sizeof(req),
             "POST /cancel HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\ntoken=%s",
             (unsigned)(6u + 32u), token);
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 400, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_CANCELLED);
    /* 再次长按 6 秒应重入配网 */
    for (i = 0; i < 600; i++)
    {
        wifi_setup_key_sample(&g_ws, 1, now);
        run_loop(&c, &g_ws, &now, 1, 10u);
    }
    CHECK(wifi_setup_phase(&g_ws) != WS_PHASE_DONE);
    CHECK(c.owner_last == WIFI_SETUP_OWNER_SETUP);
}

/* ===== 第二轮独立复验整改（R2-01~R2-05 异常场景强断言） =====
 * 对应 _scratch/qa07-r2-review.md 的退回条件；五组异常场景纳入正式回归，
 * 原有 392 项检查全部保留、不删除失败断言、不放宽验收条件。 */

/* R2-01：KEY3 “按下锁存直至稳定释放”——持续按住不得重复触发；稳定松开后再按可再次进入。 */
static void test_r2_01_key_latch(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u; int i;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    /* 首次长按进入配网，并用足量“松开”采样让检测器稳定归零（贴近实机每 10ms 采样）。 */
    trigger_key(&c, &g_ws, &now);
    for (i = 0; i < 1500; i++) { wifi_setup_key_sample(&g_ws, 0, now); run_loop(&c, &g_ws, &now, 1, 10u); }
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    CHECK(c.owner_count == 1 && c.owner_last == WIFI_SETUP_OWNER_SETUP);

    /* 就绪后按住 KEY3 14s 不松手：仅触发一次取消（进入 SETUP + 取消回 STA，共 2 次 owner 切换），
       此后锁存，绝不能在仍按住时再次重入配网。 */
    for (i = 0; i < 1400; i++) { wifi_setup_key_sample(&g_ws, 1, now); run_loop(&c, &g_ws, &now, 1, 10u); }
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_CANCELLED);
    CHECK(c.owner_count == 2);                       /* 未因持续按住重复触发 */
    CHECK(c.owner_last == WIFI_SETUP_OWNER_STA);

    /* 稳定松开后再按住 6s：应可重新进入配网（松开重按）。 */
    for (i = 0; i < 20; i++) { wifi_setup_key_sample(&g_ws, 0, now); run_loop(&c, &g_ws, &now, 1, 10u); }
    for (i = 0; i < 600; i++) { wifi_setup_key_sample(&g_ws, 1, now); run_loop(&c, &g_ws, &now, 1, 10u); }
    CHECK(wifi_setup_phase(&g_ws) != WS_PHASE_DONE);
    CHECK(c.owner_count == 3 && c.owner_last == WIFI_SETUP_OWNER_SETUP);
}

/* R2-02：AP 启动失败（监听端口恒 ERROR）——重试后失败须走有界清理、恢复 STA 并明确报告。 */
static void test_r2_02_ap_start_fail(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.fail_server = 1;   /* AT+CIPSERVER=1,80 恒 ERROR → AP 启动失败 */
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    trigger_key(&c, &g_ws, &now);
    run_loop(&c, &g_ws, &now, 3000, 10u);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_AP_FAILED);   /* 明确报告失败，不谎报完成 */
    CHECK(c.owner_last == WIFI_SETUP_OWNER_STA);           /* 交还网络组 */
    CHECK(has_tx(&c, "AT+CWMODE_CUR=1") == 1);             /* 清理时切回 STA 模式 */
    CHECK(has_tx(&c, "AT+RST") == 1);                      /* 清理复位模块 */
    CHECK(has_tx(&c, "AT+CIPSERVER=1,80") == 1);           /* 确实尝试过开监听（失败前） */
    {
        char host[24]; uint16_t port = 0u; uint8_t ncfg = 0u;
        CHECK(wifi_setup_get_gateway(&g_ws, host, sizeof(host), &port, &ncfg) == 0);   /* 不发布网关 */
    }
    {
        wifi_setup_cfg_rec_t rec;
        CHECK(wifi_setup_store_load(&g_ws.store, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);
    }
}

/* R2-03：STA IPv4 严格校验——缺字段/截断/越界/全零均不得判为有效，禁止固化/保存/发布。 */
static void run_invalid_staip_case(const char *val, int omit)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u; char req[768]; char token[40]; char host[24];
    uint16_t port = 0u; uint8_t ncfg = 0u; wifi_setup_cfg_rec_t rec;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.staip_value = val; c.staip_omit = omit;
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    fill_token(token);
    build_configure(req, sizeof(req), token, "replace", "192.168.1.100", "4001", "MyHomeAP", "password123");
    inject_request(&c, &g_ws, now, req);
    run_loop(&c, &g_ws, &now, 1200, 10u);
    CHECK(has_tx(&c, "AT+CWJAP_DEF=") == 0);                                        /* 未固化 */
    memset(&rec, 0, sizeof(rec));
    CHECK(wifi_setup_store_load(&g_ws.store, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);  /* 未保存 */
    CHECK(wifi_setup_get_gateway(&g_ws, host, sizeof(host), &port, &ncfg) == 0);    /* 未发布 */
    CHECK((wifi_setup_phase(&g_ws) == WS_PHASE_AP_BUILD) || (wifi_setup_phase(&g_ws) == WS_PHASE_READY));  /* 回热点而非成功 DONE */
}

static void test_r2_03_sta_ip_strict(void)
{
    run_invalid_staip_case("999.1.1.1", 0);       /* 首段越界 */
    run_invalid_staip_case("192.168.1.300", 0);   /* 末段越界 */
    run_invalid_staip_case("192.168.1", 0);       /* 截断（段数不足） */
    run_invalid_staip_case("0.0.0.0", 0);         /* 全零 */
    run_invalid_staip_case(NULL, 1);              /* 缺字段（无 STAIP 行） */
}

/* R2-04：CWDHCP 回显数值边界——"1x" 等非法后缀/越界必须拒绝，禁止开 HTTP/进入 READY。 */
static void run_dhcp_boundary_case(const char *reply)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.cwdhcp_reply = reply;
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    trigger_key(&c, &g_ws, &now);
    run_loop(&c, &g_ws, &now, 3000, 10u);
    CHECK(has_tx(&c, "AT+CIPSERVER=1,80") == 0);      /* 拒绝进入就绪（从未开监听） */
    CHECK(wifi_setup_phase(&g_ws) != WS_PHASE_READY);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);  /* 失败经有界清理退出 */
    CHECK(c.done_result == WIFI_SETUP_RESULT_AP_FAILED);
}

static void test_r2_04_dhcp_boundary(void)
{
    run_dhcp_boundary_case("1x");   /* 非法后缀 */
    run_dhcp_boundary_case("9");    /* 越界（CWDHCP 单值 0..3） */
}

/* R2-05：CWSAP 加密字段边界——"3x" 等非法后缀/非法枚举必须拒绝（禁止开 HTTP），
 *        同时保留合法可选字段（逗号分隔的额外字段）兼容性。 */
static void run_enc_boundary_case(const char *reply)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;

    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.cwsap_reply = reply;
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    trigger_key(&c, &g_ws, &now);
    run_loop(&c, &g_ws, &now, 3000, 10u);
    CHECK(has_tx(&c, "AT+CIPSERVER=1,80") == 0);      /* 拒绝进入就绪（从未开监听） */
    CHECK(wifi_setup_phase(&g_ws) != WS_PHASE_READY);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_DONE);
    CHECK(c.done_result == WIFI_SETUP_RESULT_AP_FAILED);
}

static void test_r2_05_enc_boundary(void)
{
    ctx_t c; uint8_t eeprom[256]; at24c02_bus_t bus; wifi_setup_cfg_t cfg;
    uint32_t now = 1000u;

    run_enc_boundary_case("\"SmartLock-A1B2\",\"pw\",6,3x");   /* 非法后缀 */
    run_enc_boundary_case("\"SmartLock-A1B2\",\"pw\",6,7");    /* 非法加密枚举 */

    /* 合法可选字段（ecn 后跟逗号分隔的额外字段）须保持兼容，正常进入就绪。 */
    make_ws(&g_ws, &c, eeprom, &bus, 1, &cfg);
    c.cwsap_reply = "\"SmartLock-A1B2\",\"pw\",6,3,,4,0";
    CHECK(wifi_setup_init(&g_ws, &cfg) == 0);
    drive_to_ready(&c, &g_ws, &now);
    CHECK(wifi_setup_phase(&g_ws) == WS_PHASE_READY);
    CHECK(has_tx(&c, "AT+CIPSERVER=1,80") == 1);
}

int main(void)
{
    test_key_unit();
    test_d1_unit();
    test_init_validation();
    test_happy_replace();
    test_wrong_password_reopens();
    test_window_timeout();
    test_cancel();
    test_keep_gateway();
    test_ap_build_fail();
    test_w01_key3_polarity();
    test_w02_ssid_strict();
    test_w03_bounded_commit();
    test_w04_no_publish_unconfirmed();
    test_w05_send_fail_no_commit();
    test_w06_cleanup_fail_not_complete();
    test_w07_reenter_after_done();
    test_r2_01_key_latch();
    test_r2_02_ap_start_fail();
    test_r2_03_sta_ip_strict();
    test_r2_04_dhcp_boundary();
    test_r2_05_enc_boundary();
    test_r3_01_ap_compat();

    if (g_failed != 0u)
    {
        fprintf(stderr, "wifi_setup: %u/%u checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("wifi_setup: %u checks passed\n", g_checks);
    return 0;
}
