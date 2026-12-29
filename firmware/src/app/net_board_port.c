#ifdef LOCK_INTEG
/*
 * net_board_port —— 板端联网链路总装（第 42 轮整机集成）。
 *
 * 所有权统一（docs/38 §8、docs/40 §5）：
 *   - USART3 + ESP-01 STA 状态机由 01 的 net_link.c 独占（net_link_start/net_link_loop/
 *     net_link_tcp_send/net_link_tcp_up）；本文件不再直接碰 bsp_usart3/net_esp_sta，
 *     只注册 net_link_tls_t 回调（on_tcp/on_rx/on_tx_done）作为 TLS 字节流上层；
 *   - 本文件负责 net_time（bsp_rtc + BKP DR1 可信标记）、net_tls（Mbed TLS 3.6.8
 *     TLS 1.3 双向认证）、net_board（v6 会话）与 net_auth（管理口令 PBKDF2）；
 *   - 业务数据/事件/管理操作全部经 lock_integ 只读快照/事件窗口与 rtos_admin_*，
 *     不复制第二套认证或权限状态；
 *   - 仅由独立 Net 任务调用 net_board_port_loop()（非阻塞，10ms）；Input 任务不再泵
 *     net_link，也不在 2 KiB 栈上执行 TLS 握手。
 *
 * 本地配对配置来自未入库的 firmware/config/net_provision.local.h（NET_PROVISION_LOCAL）；
 * 联网配置运行时来自 AT24C02 存储记录（net_prov_policy 决策）：有记录→ESP 凭据+记录网关，
 * 无记录→离线等配网；编译期 NET_LINK_* 默认空，仅显式 NET_LINK_USE_LOCAL_CFG 时用于本地
 * 受控调试注入（默认关闭）。
 * 未配对构建为空翻译单元（默认构建/未配对镜像零回归）。
 */
#include <string.h>

#include "net_board_port.h"
#include "net_time.h"
#include "net_tls.h"
#include "net_board.h"
#include "net_auth.h"
#include "net_link.h"
#include "net_link_cfg.h"
#include "bsp_rtc.h"
#include "bsp_usart3.h"
#include "bsp_i2c1.h"
#include "h1_io.h"
#include "lock_integ.h"
#include "rtos_admin.h"
#include "wifi_setup.h"
#include "wifi_setup_store.h"
#include "net_prov_policy.h"
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"

#ifdef NET_TLS_DIAG
#include "h1_io.h"
extern void net_link_diag_ring(const char *line);
/* 诊断构建：给 net_tls.c 提供新鲜毫秒时基，用于记录各阶段真实耗时。 */
uint32_t net_tls_diag_tick(void)
{
    return (uint32_t)xTaskGetTickCount();
}
extern volatile uint32_t g_net_link_rx_bytes;
extern volatile uint32_t g_net_link_feed_bytes;
extern volatile uint32_t g_net_link_rx_to_tls;
extern volatile uint32_t g_net_link_rx_unbound;
extern volatile uint32_t g_net_link_tcp_tx_accept;
extern volatile uint32_t g_net_link_tcp_tx_deny;
extern volatile uint32_t g_net_link_tcp_tx_ok;
extern volatile uint32_t g_net_link_tcp_tx_fail;
extern volatile uint32_t g_esp_rx_overflow;
extern volatile uint32_t g_esp_rx_errors;
extern volatile uint32_t g_esp_rx_ore;
extern volatile uint32_t g_esp_tx_done;
extern volatile uint32_t g_esp_tx_errors;
#endif

#if defined(NET_PROVISION_LOCAL)
#include "net_provision.local.h"
#else
#include "net_provision_stub.h"
#endif

#if defined(NET_PROVISION_ENABLED) && (NET_PROVISION_ENABLED == 1)

/* 手机配网（v0.5.0 P1）热点凭据：由 net-provision.mjs 生成进本地头（不入库）；缺失则拒绝启动配网。 */
#ifndef NET_PROV_AP_SSID
#define NET_PROV_AP_SSID ""
#endif
#ifndef NET_PROV_AP_PWD
#define NET_PROV_AP_PWD ""
#endif
/* 24C02 网关分区是否已实板核实：默认 0（fail-closed，不读写 24C02）；核实后本地头改为 1。 */
#ifndef NET_PROV_STORE_CONFIRMED
#define NET_PROV_STORE_CONFIRMED 0
#endif

#define PORT_RECONNECT_DELAY_MS 5000u
#define PORT_LOCKOUT_DR          RTC_BKP_DR2
#define PORT_LOCKOUT_MAGIC       0x4C4B0000u

static net_time_t        s_time;
static net_time_backend_t s_time_be; /* 必须静态存储：net_time_init 只保存后端指针 */
static net_tls_t         s_tls;
static net_board_t       s_board;
static net_auth_cfg_t    s_auth;
static uint8_t           s_salt[NET_AUTH_SALT_MAX];
static uint8_t           s_hash[NET_AUTH_HASH_MAX];
static net_esp_sta_cfg_t s_link_cfg;
static net_link_tls_t    s_link_tls;

static RTC_HandleTypeDef s_bkp;
static uint8_t  s_inited;
static uint8_t  s_tls_started;
static uint8_t  s_board_started;
static uint8_t  s_need_tls;
static uint8_t  s_link_restart_pending;
static uint32_t s_reconnect_at_ms;
static uint32_t s_last_now_ms;
static uint32_t s_last_error;

/* ---- v0.5.0 P1 手机配网（wifi_setup）状态 ---- */
static wifi_setup_t s_ws;
static uint8_t      s_ws_ready;        /* 1=热点凭据/RNG 有效，配网可用 */
static uint32_t s_next_cfg_read;
static uint8_t      s_link_ok;         /* 1=当前基线 net_link 配置已成功启动 */
#if (NET_PROV_STORE_CONFIRMED != 0)
static char         s_gw_host[64];     /* 有 24C02 记录时承接网关地址（s_link_cfg 指向它） */
#endif
static volatile uint32_t s_prov_done_count;
static volatile int      s_prov_last_result;

#ifdef NET_TLS_DIAG
static char     s_dg_line[200];
static uint32_t s_dg_printed_seq;

static size_t dg_str(size_t p, const char *s)
{
    while ((*s != '\0') && ((p + 1u) < sizeof(s_dg_line)))
    {
        s_dg_line[p++] = *s++;
    }
    s_dg_line[p] = '\0';
    return p;
}

static size_t dg_i32(size_t p, int32_t v)
{
    char t[12];
    size_t n = 0u;
    uint32_t u;

    if (v < 0)
    {
        if ((p + 1u) < sizeof(s_dg_line)) { s_dg_line[p] = '-'; }
        p++;
        u = (uint32_t)(-(v + 1)) + 1u;
    }
    else
    {
        u = (uint32_t)v;
    }
    if (u == 0u)
    {
        t[n++] = '0';
    }
    else
    {
        while (u > 0u) { t[n++] = (char)('0' + (u % 10u)); u /= 10u; }
    }
    while (n > 0u)
    {
        n--;
        if ((p + 1u) < sizeof(s_dg_line)) { s_dg_line[p] = t[n]; }
        p++;
    }
    if (p < sizeof(s_dg_line)) { s_dg_line[p] = '\0'; }
    return p;
}

static size_t dg_kv(size_t p, const char *k, int32_t v)
{
    p = dg_str(p, " ");
    p = dg_str(p, k);
    p = dg_str(p, "=");
    return dg_i32(p, v);
}

static void dg_send(size_t p)
{
    uint8_t tries;

    if (p >= sizeof(s_dg_line)) { p = sizeof(s_dg_line) - 1u; }
    s_dg_line[p] = '\0';
    if (p == 0u)
    {
        return;
    }
    /* 诊断行必须送达：串口 TX 被心跳占用时短暂让出重试，避免关键现场被丢弃。 */
    for (tries = 0u; tries < 60u; tries++)
    {
        if (bsp_uart1_send_heartbeat((const uint8_t *)s_dg_line, (uint32_t)p) != BSP_UART1_TX_SKIPPED_BUSY)
        {
            break;
        }
        vTaskDelay(1);
    }
}

/* 输出一条 TLS 诊断快照（只含数字，不含收发载荷）。 */
static void dg_dump_snap(const char *tag, const net_tls_diag_t *d)
{
    size_t p = 0u;

    p = dg_str(p, tag);
    p = dg_kv(p, "conn", (int32_t)d->conn);
    p = dg_kv(p, "t", (int32_t)d->now_ms);
    p = dg_kv(p, "r", (int32_t)d->reason);
    p = dg_kv(p, "rc", (int32_t)d->rc);
    p = dg_kv(p, "hs", (int32_t)d->hs_rc);
    p = dg_kv(p, "io", (int32_t)d->io_rc);
    p = dg_kv(p, "ph", (int32_t)d->phase);
    p = dg_kv(p, "tx", (int32_t)d->tx_state);
    p = dg_kv(p, "req", (int32_t)d->req_len);
    p = dg_kv(p, "tl", (int32_t)d->tx_len);
    p = dg_kv(p, "rx", (int32_t)d->rx_count);
    p = dg_kv(p, "fed", (int32_t)d->rx_fed);
    p = dg_kv(p, "tok", (int32_t)d->tx_ok);
    p = dg_kv(p, "ltok", (int32_t)d->last_tx_ok);
    p = dg_str(p, "\r\n");
    dg_send(p);
}

static void port_diag_tls(void)
{
    net_tls_diag_t cur;
    net_tls_diag_t prev;
    uint32_t seq = 0u;

    net_tls_diag_peek(&cur, &prev, &seq);
    if ((seq == 0u) || (seq == s_dg_printed_seq))
    {
        return;
    }
    s_dg_printed_seq = seq;
    dg_dump_snap("TLD", &cur);
    if (prev.conn != 0u)
    {
        dg_dump_snap("TLP", &prev);
    }
}

/* 输出板端链路状态计数（脱敏，只含数字）。 */
static void port_diag_state(const char *tag, uint32_t now_ms)
{
    size_t p = 0u;
    int32_t tlsst = -1;
    int32_t tlserr = 0;

    if (s_tls_started != 0u)
    {
        tlsst = (int32_t)net_tls_state(&s_tls);
        tlserr = (int32_t)net_tls_last_error(&s_tls);
    }
    p = dg_str(p, tag);
    p = dg_kv(p, "t", (int32_t)now_ms);
    p = dg_kv(p, "err", (int32_t)s_last_error);
    p = dg_kv(p, "tlsst", tlsst);
    p = dg_kv(p, "tlserr", tlserr);
    p = dg_kv(p, "txst", (int32_t)s_tls.tx_state);
    p = dg_kv(p, "rxb", (int32_t)g_net_link_rx_bytes);
    p = dg_kv(p, "fed", (int32_t)g_net_link_feed_bytes);
    p = dg_kv(p, "rxt", (int32_t)g_net_link_rx_to_tls);
    p = dg_kv(p, "rxu", (int32_t)g_net_link_rx_unbound);
    p = dg_kv(p, "txa", (int32_t)g_net_link_tcp_tx_accept);
    p = dg_kv(p, "txd", (int32_t)g_net_link_tcp_tx_deny);
    p = dg_kv(p, "txo", (int32_t)g_net_link_tcp_tx_ok);
    p = dg_kv(p, "txf", (int32_t)g_net_link_tcp_tx_fail);
    p = dg_kv(p, "ovf", (int32_t)g_esp_rx_overflow);
    p = dg_kv(p, "era", (int32_t)g_esp_rx_errors);
    p = dg_kv(p, "ore", (int32_t)g_esp_rx_ore);
    p = dg_kv(p, "gtd", (int32_t)g_esp_tx_done);
    p = dg_kv(p, "gte", (int32_t)g_esp_tx_errors);
    p = dg_str(p, "\r\n");
    dg_send(p);
}
#endif /* NET_TLS_DIAG */

/* ---- 小工具 ---- */

static int hex_nibble(char c)
{
    if ((c >= '0') && (c <= '9')) return c - '0';
    if ((c >= 'a') && (c <= 'f')) return c - 'a' + 10;
    if ((c >= 'A') && (c <= 'F')) return c - 'A' + 10;
    return -1;
}

static int hex_parse(const char *hex, uint8_t *out, size_t cap, uint8_t *out_len)
{
    size_t n = strlen(hex);
    size_t i;

    if (((n % 2u) != 0u) || ((n / 2u) > cap))
    {
        return -1;
    }
    for (i = 0u; i < n; i += 2u)
    {
        int hi = hex_nibble(hex[i]);
        int lo = hex_nibble(hex[i + 1u]);
        if ((hi < 0) || (lo < 0))
        {
            return -1;
        }
        out[i / 2u] = (uint8_t)((hi << 4) | lo);
    }
    *out_len = (uint8_t)(n / 2u);
    return 0;
}

static uint32_t bkp_read(uint32_t reg)
{
    return HAL_RTCEx_BKUPRead(&s_bkp, reg);
}

static void bkp_write(uint32_t reg, uint32_t val)
{
    HAL_RTCEx_BKUPWrite(&s_bkp, reg, val);
}

/* ---- 时间后端（bsp_rtc + BKP DR1 可信标记） ---- */

static int be_rtc_get(void *ctx, uint32_t *unix_out)
{
    (void)ctx;
    return (bsp_rtc_get_unix(unix_out) == 0) ? 0 : -1;
}

static int be_rtc_set(void *ctx, uint32_t unix_sec)
{
    (void)ctx;
    return (bsp_rtc_set_unix(unix_sec) == 0) ? 0 : -1;
}

static int be_marker_get(void *ctx, uint32_t *marker_out)
{
    (void)ctx;
    *marker_out = bkp_read(RTC_BKP_DR1);
    return 0;
}

static int be_marker_set(void *ctx, uint32_t marker)
{
    (void)ctx;
    bkp_write(RTC_BKP_DR1, marker);
    return 0;
}

static uint32_t port_time_now(void *ctx)
{
    (void)ctx;
    return net_time_now(&s_time);
}

/* 单调毫秒时基（与 Net 任务同一 tick 源）：握手计时起止与长调用后复核都取新鲜值。 */
static uint32_t port_mono_ms(void *ctx)
{
    (void)ctx;
    return (uint32_t)xTaskGetTickCount();
}

/* ---- 硬件 RNG（STM32F407 RNG 外设） ---- */

static int rng_hw(void *ctx, uint8_t *out, size_t len)
{
    size_t i = 0u;
    uint8_t b;
    (void)ctx;

    if ((out == NULL) || (len == 0u))
    {
        return -1;
    }
    __HAL_RCC_RNG_CLK_ENABLE();
    /* STM32F4 RNG 除 RCC 时钟外还需置位 RNG_CR.RNGEN 才会产生数据（此前漏置位导致 DRDY 永不就绪）。 */
    if ((RNG->CR & RNG_CR_RNGEN) == 0u)
    {
        RNG->CR |= RNG_CR_RNGEN;
    }
    while (i < len)
    {
        uint32_t guard = 200000u;
        uint32_t v;
        while (((RNG->SR & RNG_SR_DRDY) == 0u) && (guard > 0u))
        {
            guard--;
        }
        if (guard == 0u)
        {
            return -1;
        }
        if ((RNG->SR & (RNG_SR_SEIS | RNG_SR_CECS)) != 0u)
        {
            (void)RNG->DR;
            RNG->SR = 0u; /* SEIS/CECS 写 0 清除 */
            return -1;
        }
        v = RNG->DR;
        for (b = 0u; (b < 4u) && (i < len); b++)
        {
            out[i++] = (uint8_t)((v >> (8u * b)) & 0xFFu);
        }
    }
    return 0;
}

/* 临时码签发随机源（docs/04 §3、docs/43 §3）：复用板载硬件 RNG，绝不使用确定性替身。 */
static int port_pin_rand_fill(void *ctx, uint8_t *out, uint32_t len)
{
    return (rng_hw(ctx, out, (size_t)len) == 0) ? 1 : 0;
}

/* ---- TLS 发送回调（经 01 net_link TCP 通道异步 CIPSEND） ---- */

static int port_tls_tx(void *io, const uint8_t *data, size_t len)
{
    int rc;
    (void)io;

    if (net_link_tcp_up() == 0)
    {
#ifdef NET_TLS_DIAG
        net_tls_diag_note_io(-1001);
#endif
        return -1;
    }
    rc = net_link_tcp_send(data, len, 2000u);
#ifdef NET_TLS_DIAG
    net_tls_diag_note_io(rc);
#endif
    if (rc == 0)
    {
        return 0;
    }
    /* TCP 仍在线时发送失败按“暂时忙”处理，由 net_tls 下一拍重试；链路断开会回调 on_tcp(0)。 */
    return (net_link_tcp_up() != 0) ? NET_TLS_IO_BUSY : -1;
}

/* ---- 管理口令验证（PBKDF2-HMAC-SHA256 加盐哈希） ---- */

static int port_pw_verify(void *user, const char *password, size_t len)
{
    lock_integ_net_snapshot_t snap;
    int rc;
    (void)user;

    /* 已持久化的管理员摘要优先（改密后立即生效）；未持久化/快照未就绪时回退编译期配对配置 s_auth。 */
    if ((lock_integ_net_snapshot(&snap) == 0) && (snap.admin_set != 0u) &&
        (snap.admin_salt_len == (uint8_t)NET_AUTH_SALT_MAX) &&
        (snap.admin_hash_len == (uint8_t)NET_AUTH_HASH_MAX))
    {
        net_auth_cfg_t cfg;
        cfg.salt = snap.admin_salt;
        cfg.salt_len = snap.admin_salt_len;
        cfg.hash = snap.admin_hash;
        cfg.hash_len = snap.admin_hash_len;
        cfg.iterations = snap.admin_iter;
        rc = net_auth_verify_pbkdf2_sha256(&cfg, password, len);
        return (rc == 1) ? 1 : 0;
    }
    rc = net_auth_verify_pbkdf2_sha256(&s_auth, password, len);
    return (rc == 1) ? 1 : 0;
}

/* 改密：用板载硬件 RNG 生成 16B 新盐并派生 PBKDF2 摘要（在 Net 任务执行，不落盘、不外传明文）。
 * 返回 1=成功；<0=RNG/派生失败（上层回 BUSY，不报成功）。 */
static int port_pw_prepare(void *user, const char *password, size_t len,
                           uint8_t *salt, uint8_t *salt_len,
                           uint8_t *hash, uint8_t *hash_len, uint32_t *iterations)
{
    (void)user;

    if ((password == NULL) || (salt == NULL) || (salt_len == NULL) ||
        (hash == NULL) || (hash_len == NULL) || (iterations == NULL))
    {
        return NET_AUTH_ERR_ARG;
    }
    if (rng_hw(NULL, salt, (size_t)NET_AUTH_SALT_MAX) != 0)
    {
        return -1; /* 真随机源不可用：绝不使用确定性盐 */
    }
    *salt_len = (uint8_t)NET_AUTH_SALT_MAX;
    *iterations = (uint32_t)NET_CFG_ADMIN_ITER;
    if (net_auth_derive_pbkdf2_sha256(salt, *salt_len, *iterations, password, len, hash) != 1)
    {
        return -1;
    }
    *hash_len = (uint8_t)NET_AUTH_HASH_MAX;
    return 1;
}

static int port_lockout_load(void *user, uint8_t *fails, uint32_t *until_unix)
{
    uint32_t v;
    uint32_t u;
    (void)user;
    v = bkp_read(PORT_LOCKOUT_DR);
    u = bkp_read(RTC_BKP_DR3);
    if ((v & 0xFFFF0000u) == PORT_LOCKOUT_MAGIC)
    {
        *fails = (uint8_t)(v & 0xFFu);
        *until_unix = u;
    }
    else
    {
        *fails = 0u;
        *until_unix = 0u;
    }
    return 0;
}

static int port_lockout_save(void *user, uint8_t fails, uint32_t until_unix)
{
    (void)user;
    bkp_write(PORT_LOCKOUT_DR, PORT_LOCKOUT_MAGIC | (uint32_t)fails);
    bkp_write(RTC_BKP_DR3, until_unix);
    return 0;
}

/* ---- net_board ops 绑定 01 lock_integ/rtos_admin ---- */

static int port_stat(void *user, uint8_t *state, uint16_t *cards, uint16_t *fps)
{
    lock_integ_net_snapshot_t snap;
    (void)user;

    /* 业务就绪判断：lock_integ 未完成初始化前 STAT 返回 BUSY，不把未就绪当就绪。 */
    if (lock_integ_net_snapshot(&snap) != 0)
    {
        return -1;
    }
    *state = snap.state;
    *cards = snap.cards;
    *fps = snap.fps;
    return 0;
}

static int port_session_open(void *user, uint32_t session_id, uint32_t op_mask)
{
    (void)user;
    /* AUTH 成功：绑定 op1..op7（含远程开锁）守卫。 */
    return rtos_admin_auth_open(session_id);
}

static void port_session_close(void *user, uint32_t session_id)
{
    (void)user;
    /* 只在 Input 上下文取消进行中的异步操作（rtos_admin 置 cancel_pending）。 */
    rtos_admin_session_close(session_id);
}

static int port_admin_submit(void *user, const net_board_admin_req_t *req)
{
    rtos_admin_req_t r;
    int rc;
    (void)user;

    memset(&r, 0, sizeof(r));
    r.req_id = req->req_id;
    r.session_id = net_board_admin_session(&s_board);
    r.op = req->op;
    r.user_id = req->user_id;
    r.timeout_ms = req->timeout_ms;
    r.page = req->page;
    memcpy(r.uid, req->uid, sizeof(r.uid));
    r.uid_len = req->uid_len;
    memcpy(r.pin, req->pin, sizeof(r.pin));
    /* TEMPPW / MODE 补充字段（docs/43 §3）：原样透传给 rtos_admin，未用字段由 memset 清零。 */
    r.expire_sec = req->expire_sec;
    r.max_uses = req->max_uses;
    r.index = req->index;
    r.flag = req->flag;
    memcpy(r.ref, req->ref, sizeof(r.ref));
    /* 管理员改密（SETAPW）新口令摘要：必须透传 salt/hash/iterations。
     * 遗漏会把全 0 摘要送进 rtos_admin，被固定长度校验拒绝（salt_len!=16）→ -1 → 前端显示 PARAM。 */
    r.salt_len = req->salt_len;
    r.hash_len = req->hash_len;
    r.iterations = req->iterations;
    memcpy(r.salt, req->salt, sizeof(r.salt));
    memcpy(r.hash, req->hash, sizeof(r.hash));
    /* v0.6.0 人员管理：游标与姓名原样透传（姓名在 net_board 已按 ≤96 B 校验并以 NUL 结尾）。 */
    r.after_user_id = req->after_user_id;
    memcpy(r.name, req->name, sizeof(r.name));
    r.name[sizeof(r.name) - 1u] = '\0';
    rc = rtos_admin_submit(&r);
    memset(r.pin, 0, sizeof(r.pin));
    memset(r.hash, 0, sizeof(r.hash));
    return rc;
}

static int port_admin_poll(void *user, net_board_admin_result_t *res)
{
    rtos_admin_result_t rr;
    (void)user;

    if (rtos_admin_take_result(&rr) != 1)
    {
        return 0;
    }
    memset(res, 0, sizeof(*res));
    res->req_id = rr.req_id;
    res->op = rr.op;
    res->rc = rr.rc;
    res->page = rr.page;
    res->kind = (rr.kind == RTOS_ADMIN_RES_ACCEPTED) ? NET_BOARD_RES_ACCEPTED
                                                      : NET_BOARD_RES_FINAL;
    if (rr.uid_len <= sizeof(res->uid))
    {
        memcpy(res->uid, rr.uid, rr.uid_len);
        res->uid_len = rr.uid_len;
    }
    /* TEMPPW / MODE 查询结果字段（docs/43 §3）：写操作或无数据时均为 0，按 op 解释。 */
    res->count = rr.count;
    res->flag = rr.flag;
    res->expire_sec = rr.expire_sec;
    res->max_uses = rr.max_uses;
    res->left = rr.left;
    memcpy(res->ref, rr.ref, sizeof(res->ref));
    /* v0.6.0 人员管理查询结果透传。 */
    res->user_id = rr.user_id;
    res->found = rr.found;
    res->enabled = rr.enabled;
    memcpy(res->name, rr.name, sizeof(res->name));
    return 1;
}

static void port_admin_cancel(void *user)
{
    (void)user;
    /* 不在 Net 任务直接进 lock_integ 静态状态：只置取消待处理，由 Input 任务取消。 */
    rtos_admin_session_close(0u);
}

static int port_pw_info(void *user, uint32_t *user_id)
{
    lock_integ_net_snapshot_t snap;
    (void)user;
    if (lock_integ_net_snapshot(&snap) != 0)
    {
        return -1;
    }
    *user_id = snap.pin_bound_user;
    return 0;
}

static int port_cards_count(void *user, uint16_t *count)
{
    lock_integ_net_snapshot_t snap;
    (void)user;
    if (lock_integ_net_snapshot(&snap) != 0)
    {
        return -1;
    }
    *count = snap.cards;
    return 0;
}

static int port_list(void *user, int fp, int cursor, lock_credential_page_t *out)
{
    int rc;
    (void)user;
    /* Snapshot only. No I/O or JSON encoding with scheduling suspended. */
    vTaskSuspendAll();
    rc = lock_integ_net_list(fp, cursor, out);
    (void)xTaskResumeAll();
    return rc;
}

static int port_fpcnt(void *user, uint16_t *count)
{
    lock_integ_net_snapshot_t snap;
    (void)user;
    if (lock_integ_net_snapshot(&snap) != 0)
    {
        return -1;
    }
    *count = snap.fps;
    return 0;
}

static int port_sync_plan(void *user, uint64_t after_id, uint32_t *count, int *conflict)
{
    lock_event_sync_plan_t plan;
    lock_event_window_t *w;
    int rc;
    (void)user;

    *count = 0u;
    *conflict = 0;
    w = lock_integ_event_window();
    if (w == NULL)
    {
        return 0;
    }
    vTaskSuspendAll();
    rc = lock_integ_event_sync_base(after_id);
    if (rc == 0) { rc = lock_event_window_sync_plan(w, (lock_sequence_t)after_id, &plan); }
    else { rc = LOCK_EVENT_CONFLICT; }
    (void)xTaskResumeAll();
    if (rc == LOCK_EVENT_CONFLICT)
    {
        *conflict = 1;
        return 10;
    }
    if (rc != LOCK_EVENT_OK)
    {
        return 7;
    }
    *count = plan.count;
    return 0;
}

static void map_event(const lock_event_t *src, net_board_event_t *dst)
{
    memset(dst, 0, sizeof(*dst));
    dst->id = src->id;
    dst->occurred_ms = src->occurred_ms;
    dst->time_trusted = src->time_trusted;
    /* 门久开告警必须先判，勿落入 UNLOCK/DENY（其 result 恒 OK，会误判为开锁）。 */
    if (lock_event_is_door_long(src) != 0)
    {
        dst->kind = NET_BOARD_EV_ALERT;
        dst->alert_status = (uint8_t)((lock_event_door_long_recovered(src) != 0) ? 1u : 0u);
        dst->ref_id = lock_event_door_long_ref(src);
        dst->method = 'L';
        return;
    }
    dst->kind = (src->result == LOCK_EVENT_RESULT_OK) ? NET_BOARD_EV_UNLOCK : NET_BOARD_EV_DENY;
    dst->method = lock_event_window_method_char(src->method);
    dst->person_id = src->person_id;
    if (src->method == LOCK_EVENT_METHOD_FP)
    {
        dst->page = (uint16_t)(src->credential_ref & 0xFFFFu);
    }
    if ((src->method == LOCK_EVENT_METHOD_CARD) && (src->uid_len <= sizeof(dst->uid)))
    {
        memcpy(dst->uid, src->uid, src->uid_len);
        dst->uid_len = src->uid_len;
    }
}

static int port_sync_next(void *user, uint64_t after_id, uint32_t *index_io, net_board_event_t *ev)
{
    lock_event_t lev;
    lock_event_window_t *w;
    int rc;
    (void)user;

    w = lock_integ_event_window();
    if (w == NULL)
    {
        return 0;
    }
    memset(&lev, 0, sizeof(lev));
    rc = lock_event_window_sync_next(w, (lock_sequence_t)after_id, index_io, &lev);
    if (rc == 1)
    {
        map_event(&lev, ev);
        return 1;
    }
    return (rc == 0) ? 0 : -1;
}

static int port_live_poll(void *user, uint64_t after_cursor, net_board_event_t *ev)
{
    lock_event_t lev;
    lock_event_window_t *w;
    uint32_t idx = 0u;
    int rc;
    (void)user;

    w = lock_integ_event_window();
    if (w == NULL)
    {
        return 0;
    }
    memset(&lev, 0, sizeof(lev));
    rc = lock_event_window_sync_next(w, (lock_sequence_t)after_cursor, &idx, &lev);
    if (rc == 1)
    {
        map_event(&lev, ev);
        return 1;
    }
    return 0;
}

static int port_event_reserve(void *user, uint64_t *id)
{
    (void)user;
    return lock_integ_event_reserve(id);
}

static int port_time_set(void *user, uint32_t unix_sec)
{
    (void)user;
    if (net_time_sync_gateway(&s_time, unix_sec) != 0)
    {
        return -1;
    }
    lock_integ_set_clock(unix_sec, 1u);
    return 0;
}

static uint64_t port_utc_ms(void *user, uint8_t *trusted)
{
    uint32_t sec;
    (void)user;

    if (net_time_is_trusted(&s_time) == 0u)
    {
        *trusted = 0u;
        return 0u;
    }
    sec = net_time_now(&s_time);
    if (sec == 0u)
    {
        *trusted = 0u;
        return 0u;
    }
    *trusted = 1u;
    return (uint64_t)sec * 1000u;
}

static int port_board_write(void *user, const uint8_t *data, size_t len)
{
    int rc;
    (void)user;

    rc = net_tls_write(&s_tls, data, len);
    if (rc > 0)
    {
        return rc;
    }
    if (rc == 0)
    {
        return 0;
    }
    return -1;
}

/* ---- 01 net_link 上层回调（TLS 字节流） ---- */

static void port_close_upper(void);

static void port_link_on_tcp(void *user, int connected)
{
    (void)user;
    if (connected != 0)
    {
        s_need_tls = 1u;
    }
    else
    {
#ifdef NET_TLS_DIAG
        port_diag_state("TLE down", s_last_now_ms);
        port_diag_tls();
#endif
        port_close_upper();
    }
}

static size_t port_link_on_rx(void *user, const uint8_t *data, size_t len)
{
    int rc;
    (void)user;

    if (s_tls_started == 0u)
    {
        return len; /* TLS 尚未建立：密文/噪声丢弃，不送 v6 业务层 */
    }
    rc = net_tls_feed(&s_tls, data, len);
    if (rc < 0)
    {
        /* 接收环溢出/失步：断开并延迟重启链路，不解析半截数据。 */
        s_last_error = (uint32_t)NET_TLS_ERR_OVERFLOW;
        port_close_upper();
        s_link_restart_pending = 1u;
        s_reconnect_at_ms = s_last_now_ms + PORT_RECONNECT_DELAY_MS;
        if (s_reconnect_at_ms == 0u)
        {
            s_reconnect_at_ms = 1u;
        }
        return len;
    }
    return (size_t)rc;
}

static void port_link_on_tx_done(void *user, int ok)
{
    (void)user;
    if (s_tls_started != 0u)
    {
        net_tls_on_tx_done(&s_tls, ok);
    }
}

/* ---- 连接管理 ---- */

static void port_close_upper(void)
{
    if (s_tls_started != 0u)
    {
        net_tls_close(&s_tls);
        s_tls_started = 0u;
    }
    if (s_board_started != 0u)
    {
        net_board_connection_down(&s_board);
        s_board_started = 0u;
    }
    s_need_tls = 0u;
}

static void port_link_fail(uint32_t now_ms, uint32_t err)
{
    s_last_error = err;
#ifdef NET_TLS_DIAG
    port_diag_state("TLE fail", now_ms);
    port_diag_tls();
#endif
    port_close_upper();
    /* TLS 失败/超时后 TCP 可能仍在，延迟 5 s 重启 01 net_link 状态机（重新 CWJAP/CIPSTART）。 */
    s_link_restart_pending = 1u;
    s_reconnect_at_ms = now_ms + PORT_RECONNECT_DELAY_MS;
    if (s_reconnect_at_ms == 0u)
    {
        s_reconnect_at_ms = 1u;
    }
}

static int port_business_ready(void)
{
    lock_integ_net_snapshot_t snap;
    return (lock_integ_net_snapshot(&snap) == 0) ? 1 : 0;
}

static void port_start_tls(uint32_t now_ms)
{
    net_tls_cfg_t cfg;

    s_need_tls = 0u;
    /* 业务就绪判断：lock_integ 初始化完成前不发起握手/管理链路（STAT 也拒绝未就绪）。 */
    if (port_business_ready() == 0)
    {
        s_need_tls = 1u; /* 下一拍再试，不把未就绪当就绪 */
        return;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.ca_pem = NET_CFG_CA_PEM;
    cfg.cert_pem = NET_CFG_CERT_PEM;
    cfg.key_pem = NET_CFG_KEY_PEM;
    cfg.server_name = NET_CFG_SERVER_NAME;
    cfg.tx = port_tls_tx;
    cfg.rng = rng_hw;
    cfg.time_ctx = &s_time;
    cfg.time_now = port_time_now;
    cfg.mono_ctx = NULL;
    cfg.mono_ms = port_mono_ms;
    cfg.handshake_timeout_ms = NET_TLS_DEFAULT_HANDSHAKE_TIMEOUT_MS;

    if (net_tls_init(&s_tls, &cfg) != 0)
    {
        port_link_fail(now_ms, (uint32_t)NET_TLS_ERR_CERT);
        return;
    }
    s_tls_started = 1u;
}

/* ================= v0.5.0 P1：手机配网（wifi_setup）接线 =================
 * 只在 Net 任务上下文执行（单独占用 USART3 时同样只经本任务泵送）：
 *   - KEY3 每拍独立采样（bsp_keys_read_raw() bit3，已按低有效取反）；
 *   - 配网窗口内 USART3 RX 交给 wifi_setup_feed，不再喂 net_link/net_esp_sta；
 *   - 退出时按结果把网关回填 s_link_cfg 并重建 net_link（替换 WiFi 后用 ESP 自身凭据模式）。
 */

static int port_prov_write(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    if ((data == NULL) || (len == 0u))
    {
        return 0;
    }
    /* 0=已入发送环受理；配网引擎自行分块/构造所有 AT 文本与 CIPSEND 负载。 */
    return bsp_usart3_send(data, (uint32_t)len, 0u);
}

static void port_prov_led(void *user, int on)
{
    (void)user;
    net_link_prov_led(on);   /* D1=PF9（低有效）：on=1 点亮 */
}

static int port_prov_rng(void *user, uint8_t *buf, size_t len)
{
    (void)user;
    return rng_hw(NULL, buf, len);
}

static void port_prov_on_done(void *user, int result)
{
    (void)user;
    s_prov_done_count++;
    s_prov_last_result = result;   /* 仅结果码，无口令/敏感材料 */
}

/*
 * 依据 24C02 存储记录配置 s_link_cfg（只填配置，不启动 net_link）。
 * 有有效记录 → 记录网关 + use_esp_cred=1；无记录/未确认/非法 → 离线态
 * （ssid/pwd 空、网关空、port 0、use_esp_cred=1，net_link_start 将因 gateway 空返回 -1 表示离线）。
 * 返回 1=命中有效记录，0=离线。confirmed=0 时编译期直接返回 0（零总线访问，fail-closed）。
 */
static int port_load_store_link(void)
{
#if (NET_PROV_STORE_CONFIRMED == 0)
    return 0;   /* 24C02 分区未实板核实：fail-closed，不读写总线，保持离线等配网 */
#else
    wifi_setup_store_t st;
    net_prov_link_t link;
    size_t n;

    if (bsp_i2c1_init() != 0)
    {
        return 0;
    }
    if (wifi_setup_store_init(&st, bsp_i2c1_bus(), bsp_i2c1_ctx(), 1u) != WIFI_SETUP_STORE_OK)
    {
        return 0;
    }
    if ((net_prov_policy_decide(&st, &link) != 0) || (link.mode != NET_PROV_LINK_STORE_GW))
    {
        return 0;
    }
    n = strlen(link.gateway_host);
    if ((n == 0u) || (n >= sizeof(s_gw_host)))
    {
        return 0;
    }
    memcpy(s_gw_host, link.gateway_host, n + 1u);
    s_link_cfg.gateway_host = s_gw_host;
    s_link_cfg.gateway_port = link.gateway_port;
    s_link_cfg.use_esp_cred = 1u;
    s_link_cfg.ssid = "";
    s_link_cfg.password = "";
    return 1;
#endif /* NET_PROV_STORE_CONFIRMED == 0 */
}

/* 配网退出后：按 24C02 存储记录恢复联网（有记录→ESP凭据+记录网关；无记录→离线）。
 * keep/replace 已把新网关写入 24C02；取消/超时/失败则记录未变，恢复到既有记录；无记录即离线。
 * 绝不使用编译期 NET_LINK_SSID/PWD/HOST/PORT 兜底。 */
static void port_prov_restore_from_store(void)
{
    s_link_cfg.ssid = "";
    s_link_cfg.password = "";
    s_link_cfg.use_esp_cred = 1u;
    s_link_cfg.gateway_host = "";
    s_link_cfg.gateway_port = 0u;
    s_link_cfg.esp_grace_retries = 0u;

    (void)port_load_store_link();

    if (net_link_start(&s_link_cfg, &s_link_tls) == 0)
    {
        s_link_ok = 1u;
    }
    else
    {
        s_link_ok = 0u;
    }
}

static void port_prov_on_owner(void *user, int owner)
{
    (void)user;
    if (owner == WIFI_SETUP_OWNER_SETUP)
    {
        /* 交出 USART3：停 STA、清上层 TLS/v6 会话与管理授权、取消待重启。 */
        s_link_restart_pending = 0u;
        s_need_tls = 0u;
        port_close_upper();
        (void)net_link_prov_enter();
        return;
    }
    /* 交还 USART3：按 24C02 存储记录恢复联网（无记录→离线），绝不回落编译期旧网。 */
    port_prov_restore_from_store();
    s_link_restart_pending = 0u;
    s_need_tls = 0u;
}

/* 启动配网（校验热点凭据/RNG；未预置则拒绝，fail-closed 不开放热点）。 */
static int port_prov_init(void)
{
    wifi_setup_cfg_t wcfg;
    uint8_t confirmed = (NET_PROV_STORE_CONFIRMED != 0u) ? 1u : 0u;

    if ((NET_PROV_AP_SSID[0] == '\0') || (NET_PROV_AP_PWD[0] == '\0'))
    {
        return -1;   /* 未生成热点名/独立口令：不启用配网 */
    }
    if (confirmed != 0u)
    {
        if (bsp_i2c1_init() == 0)
        {
            confirmed = 1u;
        }
        else
        {
            confirmed = 0u;   /* 24C02 初始化失败：存储保持 fail-closed，不写不读 */
        }
    }
    memset(&wcfg, 0, sizeof(wcfg));
    wcfg.ap_ssid = NET_PROV_AP_SSID;
    wcfg.ap_password = NET_PROV_AP_PWD;
    wcfg.write = port_prov_write;
    wcfg.on_owner = port_prov_on_owner;
    wcfg.on_done = port_prov_on_done;
    wcfg.rng = port_prov_rng;
    wcfg.led_set = port_prov_led;
    /* 总线接口始终传入（confirmed=0 时模块零总线访问，仅 fail-closed 返回 NOT_CONFIRMED）。 */
    wcfg.store_bus = bsp_i2c1_bus();
    wcfg.store_ctx = bsp_i2c1_ctx();
    wcfg.store_confirmed = confirmed;
    if (wifi_setup_init(&s_ws, &wcfg) != 0)
    {
        return -1;
    }
    s_ws_ready = 1u;
    return 0;
}


int net_board_port_init(void)
{
    net_board_ops_t bops;
    uint8_t slen = 0u;
    uint8_t hlen = 0u;
    uint32_t sec;

    memset(&s_time, 0, sizeof(s_time));
    memset(&s_tls, 0, sizeof(s_tls));
    memset(&s_board, 0, sizeof(s_board));
    memset(&s_link_cfg, 0, sizeof(s_link_cfg));
    memset(&s_link_tls, 0, sizeof(s_link_tls));
    s_inited = 0u;
    s_tls_started = 0u;
    s_board_started = 0u;
    s_need_tls = 0u;
    s_link_restart_pending = 0u;
    s_reconnect_at_ms = 0u;
    s_last_now_ms = 0u;
    s_last_error = 0u;
    s_ws_ready = 0u;
    s_link_ok = 0u;
    s_prov_done_count = 0u;
    s_prov_last_result = 0;
#if (NET_PROV_STORE_CONFIRMED != 0)
    s_gw_host[0] = '\0';
#endif
    memset(&s_ws, 0, sizeof(s_ws));

    if ((hex_parse(NET_CFG_ADMIN_SALT_HEX, s_salt, sizeof(s_salt), &slen) != 0) ||
        (hex_parse(NET_CFG_ADMIN_HASH_HEX, s_hash, sizeof(s_hash), &hlen) != 0) ||
        (slen == 0u) || (hlen != 32u))
    {
        s_last_error = (uint32_t)NET_AUTH_ERR_ARG;
        return -1;
    }
    s_auth.salt = s_salt;
    s_auth.salt_len = slen;
    s_auth.hash = s_hash;
    s_auth.hash_len = hlen;
    s_auth.iterations = (uint32_t)NET_CFG_ADMIN_ITER;

    s_bkp.Instance = RTC;
    if (bsp_rtc_init() != 0)
    {
        s_last_error = (uint32_t)BSP_RTC_ERR_INIT;
        return -2;
    }
    memset(&s_time_be, 0, sizeof(s_time_be));
    s_time_be.ctx = NULL;
    s_time_be.rtc_get = be_rtc_get;
    s_time_be.rtc_set = be_rtc_set;
    s_time_be.marker_get = be_marker_get;
    s_time_be.marker_set = be_marker_set;
    net_time_init(&s_time, &s_time_be, (uint32_t)NET_CFG_TRUSTED_UNIX);
    if (net_time_is_trusted(&s_time) != 0u)
    {
        sec = net_time_now(&s_time);
        if (sec != 0u)
        {
            lock_integ_set_clock(sec, 1u);
        }
    }
    /* 把板载硬件 RNG 绑定给 lock_integ（TEMPPW ADD 需要真随机源；失败则拒绝签发）。
     * 若 lock_integ 初始化晚于本函数，其初始化流程会保留并重新应用该绑定。 */
    {
        lock_pin_random_if_t rif;
        rif.ctx = NULL;
        rif.fill = port_pin_rand_fill;
        lock_integ_bind_random(&rif);
    }

    memset(&bops, 0, sizeof(bops));
    bops.user = &s_board;
    bops.stat = port_stat;
    bops.password_verify = port_pw_verify;
    bops.password_prepare = port_pw_prepare;
    bops.lockout_load = port_lockout_load;
    bops.lockout_save = port_lockout_save;
    bops.session_open = port_session_open;
    bops.session_close = port_session_close;
    bops.admin_submit = port_admin_submit;
    bops.admin_poll = port_admin_poll;
    bops.admin_cancel = port_admin_cancel;
    bops.pw_info = port_pw_info;
    bops.cards_count = port_cards_count;
    bops.list = port_list;
    bops.fpcnt = port_fpcnt;
    bops.sync_plan = port_sync_plan;
    bops.sync_next = port_sync_next;
    bops.live_poll = port_live_poll;
    bops.event_reserve = port_event_reserve;
    bops.time_set = port_time_set;
    bops.utc_ms = port_utc_ms;
    bops.write = port_board_write;
    if (net_board_init(&s_board, NET_CFG_DEVICE_ID, NET_CFG_FIRMWARE, &bops) != 0)
    {
        s_last_error = (uint32_t)NET_BOARD_WIRE_MAX;
        return -1;
    }

    /* 统一所有权：USART3/ESP 状态机由 01 net_link 独占；本层只挂 TLS 字节流回调。 */
    s_link_tls.user = &s_tls;
    s_link_tls.on_tcp = port_link_on_tcp;
    s_link_tls.on_rx = port_link_on_rx;
    s_link_tls.on_state = NULL;
    s_link_tls.on_tx_done = port_link_on_tx_done;

    /* 通用重试参数（不含任何口令/网关）。 */
    s_link_cfg.retry_min_ms = (uint32_t)NET_LINK_RETRY_MIN_MS;
    s_link_cfg.retry_max_ms = (uint32_t)NET_LINK_RETRY_MAX_MS;

    /*
     * 启动联网配置来源（v0.5.0 P1 路线 A，见 docs/41 §5.1）：只认 24C02 存储记录，不写死。
     *   1) 默认置离线态（ssid/pwd 空、网关空、use_esp_cred=1）；
     *   2) port_load_store_link()：有有效记录 → 记录网关 + ESP 凭据；无记录/未确认 → 保持离线；
     *   3) 仅当显式定义 NET_LINK_USE_LOCAL_CFG（默认关闭）且离线时，才允许本地受控调试注入兜底。
     * net_link_start 即使 cfg 非法（离线）也会初始化 USART3，供 KEY3 配网直接使用通道；返回 -1 表示离线。
     */
    s_link_cfg.ssid = "";
    s_link_cfg.password = "";
    s_link_cfg.use_esp_cred = 1u;
    s_link_cfg.gateway_host = "";
    s_link_cfg.gateway_port = 0u;
    s_link_cfg.esp_grace_retries = 0u;

    (void)port_load_store_link();   /* 命中则填入记录网关；未命中保持离线 */

#ifdef NET_LINK_USE_LOCAL_CFG
    if ((s_link_cfg.gateway_host[0] == '\0') && (NET_LINK_HOST[0] != '\0') && (NET_LINK_PORT != 0u))
    {
        /* 本地受控调试注入（默认关闭）：显式以 NET_LINK_* 覆盖离线态。 */
        s_link_cfg.ssid = NET_LINK_SSID;
        s_link_cfg.password = NET_LINK_PWD;
        s_link_cfg.gateway_host = NET_LINK_HOST;
        s_link_cfg.gateway_port = (uint16_t)NET_LINK_PORT;
        s_link_cfg.use_esp_cred = (NET_LINK_SSID[0] == '\0') ? 1u : 0u;
    }
#endif

    if (net_link_start(&s_link_cfg, &s_link_tls) == 0)
    {
        s_link_ok = 1u;
    }
    else
    {
        s_link_ok = 0u;   /* 离线等配网（无 24C02 记录 / 未确认） */
    }

    /* 手机配网（v0.5.0 P1）：热点凭据缺失则禁用配网；不因此阻止已有联网基线运行。 */
    (void)port_prov_init();

    if ((s_link_ok == 0u) && (s_ws_ready == 0u))
    {
        s_last_error = 0x4E4C0001u; /* 本地联网配置非法/空且配网不可用：不联网、不报成功 */
        return -1;
    }
    s_inited = 1u;
    return 0;
}

void net_board_port_loop(uint32_t now_ms)
{
    uint32_t sec;

    if (s_inited == 0u)
    {
        return;
    }
    s_last_now_ms = now_ms;

    /* 0) KEY3 采样（独立于联网状态：断网/密码错/已联网/未配对均可长按 5s 进入配网）。 */
    if (s_ws_ready != 0u)
    {
        wifi_setup_key_sample(&s_ws, wifi_setup_key3_pressed(bsp_keys_read_raw()), now_ms);
    }

    /* 0.1) 配网窗口：USART3 归 wifi_setup 独占，不喂 net_link/net_esp_sta，不推进 TLS/重连。 */
    if (net_link_prov_active() != 0)
    {
        uint8_t rx[128];
        uint32_t n;
        uint32_t guard = 0u;

        bsp_usart3_service();
        while (guard < 16u)
        {
            n = bsp_usart3_read(rx, (uint32_t)sizeof(rx));
            if (n == 0u)
            {
                break;
            }
            if (s_ws_ready != 0u)
            {
                wifi_setup_feed(&s_ws, rx, (size_t)n, now_ms);
            }
            guard++;
        }
        if (s_ws_ready != 0u)
        {
            wifi_setup_loop(&s_ws, now_ms);
        }
        sec = net_time_now(&s_time);
        if (sec != 0u)
        {
            lock_integ_set_clock(sec, 1u);
        }
        return;
    }

    /* Cold boot may leave the EEPROM bus busy. Retry only outside the
     * provisioning window. Never invent a default gateway or rewrite it. */
    if (s_link_ok == 0u && (int32_t)(now_ms - s_next_cfg_read) >= 0)
    {
        s_next_cfg_read = now_ms + 5000u;
        if (port_load_store_link() != 0 &&
            net_link_start(&s_link_cfg, &s_link_tls) == 0)
        {
            s_link_ok = 1u;
        }
    }

    /* 1) 01 独占的 USART3/ESP 状态机泵（唯一所有者）。 */
    net_link_loop(now_ms);

    /* 2) 可信时间同步到 lock_integ（集成 init 会清时钟，因此每拍按可信 RTC 续上；
     *    不可信/回退时撤销，已记录事件不回改，新事件保持时间未知待核）。 */
    sec = net_time_now(&s_time);
    if (sec != 0u)
    {
        lock_integ_set_clock(sec, 1u);
    }
    else
    {
        lock_integ_set_clock(0u, 0u);
    }

    /* 3) TLS 失败后的延迟重启（重新走 01 net_link_start，不绕过其状态机）。 */
    if ((s_link_restart_pending != 0u) &&
        ((int32_t)(now_ms - s_reconnect_at_ms) >= 0))
    {
        s_link_restart_pending = 0u;
        if (net_link_start(&s_link_cfg, &s_link_tls) != 0)
        {
            s_last_error = 0x4E4C0002u;
        }
    }

    /* 4) TCP 已通 → 业务就绪后启动 TLS 1.3 双向认证。 */
    now_ms = (uint32_t)xTaskGetTickCount();
    if ((s_need_tls != 0u) && (net_link_tcp_up() != 0))
    {
        port_start_tls(now_ms);
    }
    /* net_tls_init（证书/私钥解析等）耗时可达秒级：握手计时前重新取时基，
     * 避免 8s 握手超时从陈旧起点计时而提前到期。 */
    now_ms = (uint32_t)xTaskGetTickCount();

    /* 5) 推进 TLS 握手/收发；成功后把解密字节交 v6 会话引擎。 */
    if (s_tls_started != 0u)
    {
        int ts = net_tls_loop(&s_tls, now_ms);
#ifdef NET_TLS_DIAG
        port_diag_tls();
#endif
        if (ts == NET_TLS_ESTABLISHED)
        {
            uint8_t plain[256];
            int pn;

            if (s_board_started == 0u)
            {
                s_board_started = 1u;
                if (net_board_connection_up(&s_board, now_ms) != 0)
                {
                    port_link_fail(now_ms, (uint32_t)NET_BOARD_WIRE_MAX);
                    return;
                }
            }
            while ((pn = net_tls_read(&s_tls, plain, (size_t)sizeof(plain))) > 0)
            {
                net_board_feed(&s_board, plain, (size_t)pn, now_ms);
            }
            if (pn < 0)
            {
                port_link_fail(now_ms, (uint32_t)NET_TLS_ERR_IO);
                return;
            }
            net_board_loop(&s_board, now_ms);
            if (net_board_fatal(&s_board) != 0)
            {
                port_link_fail(now_ms, (uint32_t)NET_TLS_ERR_HANDSHAKE);
                return;
            }
        }
        else if (ts == NET_TLS_ERROR)
        {
            port_link_fail(now_ms, (uint32_t)(net_tls_last_error(&s_tls) & 0xFFFF));
            return;
        }
        else if (ts == NET_TLS_CLOSED)
        {
            port_link_fail(now_ms, (uint32_t)NET_TLS_ERR_CLOSED);
            return;
        }
    }
}

int net_board_port_time_calibrate_local(uint32_t unix_sec)
{
    if (s_inited == 0u)
    {
        return -1;
    }
    if (net_time_calibrate_local(&s_time, unix_sec) != 0)
    {
        return -1;
    }
    lock_integ_set_clock(unix_sec, 1u);
    return 0;
}

void net_board_port_stop(uint32_t now_ms)
{
    if (s_inited == 0u)
    {
        return;
    }
    if ((s_ws_ready != 0u) && (wifi_setup_phase(&s_ws) != WS_PHASE_IDLE) &&
        (wifi_setup_phase(&s_ws) != WS_PHASE_DONE))
    {
        wifi_setup_abort(&s_ws, now_ms);   /* 尽力取消在途配网并走收尾序列 */
    }
    port_close_upper();
    s_link_restart_pending = 0u;
    s_inited = 0u;
}

int net_board_port_online(void)
{
    return ((net_link_prov_active() == 0) && (s_tls_started != 0u) &&
            (net_tls_state(&s_tls) == NET_TLS_ESTABLISHED)) ? 1 : 0;
}

int net_board_port_ready(void)
{
    return ((net_link_prov_active() == 0) && (port_business_ready() != 0) &&
            (net_board_hello_done(&s_board) != 0) &&
            (net_board_synced(&s_board) != 0) &&
            (s_board.stat_sent != 0u)) ? 1 : 0;
}

uint32_t net_board_port_last_error(void)
{
    return s_last_error;
}

#else /* 未配对构建 */

int net_board_port_init(void) { return -1; }
void net_board_port_loop(uint32_t now_ms) { (void)now_ms; }
int net_board_port_time_calibrate_local(uint32_t unix_sec) { (void)unix_sec; return -1; }
void net_board_port_stop(uint32_t now_ms) { (void)now_ms; }
int net_board_port_online(void) { return 0; }
int net_board_port_ready(void) { return 0; }
uint32_t net_board_port_last_error(void) { return 0xFFFFFFFFu; }

#endif
#endif /* LOCK_INTEG */
