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
 * 联网配置来自未入库的 firmware/include/net_link.local.h（NET_LINK_HAVE_LOCAL_CFG）。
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
#include "lock_integ.h"
#include "rtos_admin.h"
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
    int rc;
    (void)user;
    rc = net_auth_verify_pbkdf2_sha256(&s_auth, password, len);
    return (rc == 1) ? 1 : 0;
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
    rc = rtos_admin_submit(&r);
    memset(r.pin, 0, sizeof(r.pin));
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

    s_link_cfg.ssid = NET_LINK_SSID;
    s_link_cfg.password = NET_LINK_PWD;
    s_link_cfg.gateway_host = NET_LINK_HOST;
    s_link_cfg.gateway_port = (uint16_t)NET_LINK_PORT;
    s_link_cfg.retry_min_ms = (uint32_t)NET_LINK_RETRY_MIN_MS;
    s_link_cfg.retry_max_ms = (uint32_t)NET_LINK_RETRY_MAX_MS;
    if (net_link_start(&s_link_cfg, &s_link_tls) != 0)
    {
        s_last_error = 0x4E4C0001u; /* 本地联网配置非法/空：不联网、不报成功 */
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
    (void)now_ms;
    if (s_inited == 0u)
    {
        return;
    }
    port_close_upper();
    s_link_restart_pending = 0u;
    s_inited = 0u;
}

int net_board_port_online(void)
{
    return ((s_tls_started != 0u) && (net_tls_state(&s_tls) == NET_TLS_ESTABLISHED)) ? 1 : 0;
}

int net_board_port_ready(void)
{
    return ((port_business_ready() != 0) &&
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
