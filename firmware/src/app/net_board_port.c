/*
 * net_board_port —— 板端联网链路总装（目标固件胶水层；主机测试不编译本文件）。
 *
 * 依据：docs/04、docs/07、docs/39、docs/40。
 * 说明：本文件包含本地配对头（含 WiFi 口令/设备私钥），仅在 NET_PROVISION_LOCAL
 *       构建中启用；未配对构建为占位实现，不发起联网。
 */
#include <string.h>

#include "net_board_port.h"
#include "net_time.h"
#include "net_tls.h"
#include "net_board.h"
#include "net_auth.h"
#include "net_esp_sta.h"
#include "bsp_rtc.h"
#include "bsp_usart3.h"
#include "lock_integ.h"
#include "rtos_admin.h"
#include "stm32f4xx_hal.h"

#if defined(NET_PROVISION_LOCAL)
#include "net_provision.local.h"
#else
#include "net_provision_stub.h"
#endif

#if defined(NET_PROVISION_ENABLED) && (NET_PROVISION_ENABLED == 1)

#define PORT_RECONNECT_DELAY_MS 5000u
#define PORT_LOCKOUT_DR          RTC_BKP_DR2
#define PORT_LOCKOUT_MAGIC       0x4C4B0000u

static net_time_t       s_time;
static net_esp_sta_t    s_sta;
static net_esp_sta_cfg_t s_esp_cfg;
static net_esp_sta_cb_t s_esp_cb;
static net_tls_t        s_tls;
static net_board_t      s_board;
static net_board_port_hooks_t s_hooks;
static net_auth_cfg_t   s_auth;
static uint8_t          s_salt[NET_AUTH_SALT_MAX];
static uint8_t          s_hash[NET_AUTH_HASH_MAX];

static RTC_HandleTypeDef s_bkp;
static uint8_t  s_inited;
static uint8_t  s_esp_inited;
static uint8_t  s_own_usart3;
static uint8_t  s_tcp_up;
static uint8_t  s_need_tls;
static uint8_t  s_tls_started;
static uint8_t  s_board_started;
static uint32_t s_reconnect_at_ms;
static uint32_t s_last_now_ms;
static uint32_t s_last_error;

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

/* ---- TLS 发送回调（经 net_esp_sta 异步 CIPSEND） ---- */

static int port_tls_tx(void *io, const uint8_t *data, size_t len)
{
    int rc;
    (void)io;

    if (net_esp_sta_state(&s_sta) != NET_ESP_STA_ONLINE)
    {
        return -1;
    }
    rc = net_esp_sta_send(&s_sta, data, len, s_last_now_ms, 2000u);
    return (rc == 0) ? 0 : NET_TLS_IO_BUSY;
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

/* ---- net_board ops 绑定 01 接口 ---- */

static int port_stat(void *user, uint8_t *state, uint16_t *cards, uint16_t *fps)
{
    (void)user;
    if ((s_hooks.stat == NULL) || (s_hooks.stat(s_hooks.ctx, state, cards, fps) != 0))
    {
        return -1;
    }
    return 0;
}

static int port_session_open(void *user, uint32_t session_id, uint32_t op_mask)
{
    (void)user;
    return rtos_admin_session_open(session_id, op_mask);
}

static void port_session_close(void *user, uint32_t session_id)
{
    (void)user;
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
    res->req_id = rr.req_id;
    res->op = rr.op;
    res->rc = rr.rc;
    res->page = rr.page;
    res->uid_len = 0u;
    if ((rr.op == NET_BOARD_OP_CARD_ENROLL) && (rr.rc == 0) && (s_hooks.last_uid != NULL))
    {
        if (s_hooks.last_uid(s_hooks.ctx, res->uid, &res->uid_len) != 0)
        {
            res->uid_len = 0u;
        }
    }
    return 1;
}

static void port_admin_cancel(void *user)
{
    (void)user;
    lock_integ_admin_cancel();
}

static int port_remote_unlock(void *user, uint32_t session_id)
{
    (void)user;
    if (s_hooks.remote_unlock == NULL)
    {
        return -1;
    }
    return s_hooks.remote_unlock(s_hooks.ctx, session_id);
}

static int port_pw_info(void *user, uint32_t *user_id)
{
    (void)user;
    if (s_hooks.pw_info == NULL)
    {
        return -1;
    }
    return s_hooks.pw_info(s_hooks.ctx, user_id);
}

static int port_cards_count(void *user, uint16_t *count)
{
    (void)user;
    if (s_hooks.cards_count == NULL)
    {
        return -1;
    }
    return s_hooks.cards_count(s_hooks.ctx, count);
}

static int port_fpcnt(void *user, uint16_t *count)
{
    (void)user;
    if (s_hooks.fpcnt == NULL)
    {
        return -1;
    }
    return s_hooks.fpcnt(s_hooks.ctx, count);
}

static int port_sync_plan(void *user, uint64_t after_id, uint32_t *count, int *conflict)
{
    lock_event_sync_plan_t plan;
    int rc;
    (void)user;

    *count = 0u;
    *conflict = 0;
    if (s_hooks.evwin == NULL)
    {
        return 0;
    }
    rc = lock_event_window_sync_plan(s_hooks.evwin, (lock_sequence_t)after_id, &plan);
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
    int rc;
    (void)user;

    if (s_hooks.evwin == NULL)
    {
        return 0;
    }
    memset(&lev, 0, sizeof(lev));
    rc = lock_event_window_sync_next(s_hooks.evwin, (lock_sequence_t)after_id, index_io, &lev);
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
    uint32_t idx = 0u;
    int rc;
    (void)user;

    if (s_hooks.evwin == NULL)
    {
        return 0;
    }
    memset(&lev, 0, sizeof(lev));
    rc = lock_event_window_sync_next(s_hooks.evwin, (lock_sequence_t)after_cursor, &idx, &lev);
    if (rc == 1)
    {
        map_event(&lev, ev);
        return 1;
    }
    return 0;
}

static int port_event_reserve(void *user, uint64_t *id)
{
    uint64_t next;
    (void)user;

    if (s_hooks.evwin == NULL)
    {
        return -1;
    }
    next = s_hooks.evwin->last_id + 1u;
    if (next > LOCK_EVENT_ID_MAX)
    {
        return -1;
    }
    s_hooks.evwin->last_id = next;
    *id = next;
    return 0;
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

/* ---- ESP-01 回调 ---- */

static int esp_write(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    return (bsp_usart3_send(data, (uint32_t)len, 20u) == 0) ? 0 : -1;
}

static void esp_on_state(void *user, net_esp_sta_state_t state)
{
    (void)user;
    (void)state;
}

static void esp_on_ip(void *user, const char *ip)
{
    (void)user;
    (void)ip;
}

static void esp_on_tcp(void *user, int connected)
{
    (void)user;
    if (connected != 0)
    {
        s_tcp_up = 1u;
        s_need_tls = 1u;
    }
    else
    {
        s_tcp_up = 0u;
        s_need_tls = 0u;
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
    }
}

static size_t esp_on_rx(void *user, const uint8_t *data, size_t len)
{
    int rc;
    (void)user;

    if ((s_tcp_up == 0u) || (s_tls_started == 0u))
    {
        return len; /* 尚未进入 TLS 的明文/噪声丢弃，不送业务层 */
    }
    rc = net_tls_feed(&s_tls, data, len);
    return (rc > 0) ? (size_t)rc : 0u;
}

static void esp_on_tx_done(void *user, int ok)
{
    (void)user;
    if (s_tls_started != 0u)
    {
        net_tls_on_tx_done(&s_tls, ok);
    }
}

/* ---- 连接管理 ---- */

static void port_link_fail(uint32_t now_ms, uint32_t err)
{
    s_last_error = err;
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
    s_tcp_up = 0u;
    if (s_esp_inited != 0u)
    {
        net_esp_sta_stop(&s_sta, now_ms);
        s_esp_inited = 0u;
    }
    s_reconnect_at_ms = now_ms + PORT_RECONNECT_DELAY_MS;
    if (s_reconnect_at_ms == 0u)
    {
        s_reconnect_at_ms = 1u;
    }
}

static void port_start_tls(uint32_t now_ms)
{
    net_tls_cfg_t cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.ca_pem = NET_CFG_CA_PEM;
    cfg.cert_pem = NET_CFG_CERT_PEM;
    cfg.key_pem = NET_CFG_KEY_PEM;
    cfg.server_name = NET_CFG_SERVER_NAME;
    cfg.tx = port_tls_tx;
    cfg.rng = rng_hw;
    cfg.time_ctx = &s_time;
    cfg.time_now = port_time_now;
    cfg.handshake_timeout_ms = NET_TLS_DEFAULT_HANDSHAKE_TIMEOUT_MS;

    s_need_tls = 0u;
    if (net_tls_init(&s_tls, &cfg) != 0)
    {
        port_link_fail(now_ms, (uint32_t)NET_TLS_ERR_CERT);
        return;
    }
    s_tls_started = 1u;
}

void net_board_port_set_hooks(const net_board_port_hooks_t *hooks)
{
    if (hooks == NULL)
    {
        memset(&s_hooks, 0, sizeof(s_hooks));
    }
    else
    {
        s_hooks = *hooks;
    }
}

int net_board_port_init(void)
{
    net_time_backend_t tbe;
    net_board_ops_t bops;
    uint8_t slen = 0u;
    uint8_t hlen = 0u;
    uint32_t sec;

    memset(&s_time, 0, sizeof(s_time));
    memset(&s_sta, 0, sizeof(s_sta));
    memset(&s_tls, 0, sizeof(s_tls));
    memset(&s_board, 0, sizeof(s_board));
    s_inited = 0u;
    s_esp_inited = 0u;
    s_tcp_up = 0u;
    s_need_tls = 0u;
    s_tls_started = 0u;
    s_board_started = 0u;
    s_reconnect_at_ms = 0u;
    s_last_now_ms = 0u;
    s_last_error = 0u;
    s_own_usart3 = 1u;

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
    tbe.ctx = NULL;
    tbe.rtc_get = be_rtc_get;
    tbe.rtc_set = be_rtc_set;
    tbe.marker_get = be_marker_get;
    tbe.marker_set = be_marker_set;
    net_time_init(&s_time, &tbe, (uint32_t)NET_CFG_TRUSTED_UNIX);
    if (net_time_is_trusted(&s_time) != 0u)
    {
        sec = net_time_now(&s_time);
        if (sec != 0u)
        {
            lock_integ_set_clock(sec, 1u);
        }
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
    bops.remote_unlock = port_remote_unlock;
    bops.pw_info = port_pw_info;
    bops.cards_count = port_cards_count;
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

    s_esp_cfg.ssid = NET_CFG_WIFI_SSID;
    s_esp_cfg.password = NET_CFG_WIFI_PASSWORD;
    s_esp_cfg.gateway_host = NET_CFG_GATEWAY_HOST;
    s_esp_cfg.gateway_port = (uint16_t)NET_CFG_GATEWAY_PORT;
    s_esp_cfg.retry_min_ms = 3000u;
    s_esp_cfg.retry_max_ms = 30000u;
    memset(&s_esp_cb, 0, sizeof(s_esp_cb));
    s_esp_cb.write = esp_write;
    s_esp_cb.on_state = esp_on_state;
    s_esp_cb.on_ip = esp_on_ip;
    s_esp_cb.on_tcp = esp_on_tcp;
    s_esp_cb.on_rx = esp_on_rx;
    s_esp_cb.on_tx_done = esp_on_tx_done;
    if (net_esp_sta_init(&s_sta, &s_esp_cfg, &s_esp_cb) != 0)
    {
        s_last_error = (uint32_t)NET_BOARD_WIRE_MAX;
        return -1;
    }
    s_esp_inited = 1u;
    s_inited = 1u;
    return 0;
}

void net_board_port_feed_esp(const uint8_t *data, size_t len, uint32_t now_ms)
{
    if (s_inited != 0u)
    {
        net_esp_sta_feed(&s_sta, data, len, now_ms);
    }
}

void net_board_port_loop(uint32_t now_ms)
{
    if (s_inited == 0u)
    {
        return;
    }
    s_last_now_ms = now_ms;

    if (s_own_usart3 != 0u)
    {
        uint8_t buf[256];
        uint32_t n;
        uint8_t rounds;

        bsp_usart3_service();
        for (rounds = 0u; rounds < 4u; rounds++)
        {
            n = bsp_usart3_read(buf, (uint32_t)sizeof(buf));
            if (n == 0u)
            {
                break;
            }
            net_esp_sta_feed(&s_sta, buf, (size_t)n, now_ms);
        }
    }

    if ((s_esp_inited == 0u) && (s_reconnect_at_ms != 0u) &&
        ((int32_t)(now_ms - s_reconnect_at_ms) >= 0))
    {
        s_reconnect_at_ms = 0u;
        if (net_esp_sta_init(&s_sta, &s_esp_cfg, &s_esp_cb) == 0)
        {
            s_esp_inited = 1u;
        }
        else
        {
            s_reconnect_at_ms = now_ms + PORT_RECONNECT_DELAY_MS;
        }
    }

    if (s_esp_inited != 0u)
    {
        net_esp_sta_loop(&s_sta, now_ms);
    }

    if ((s_need_tls != 0u) && (s_esp_inited != 0u) &&
        (net_esp_sta_state(&s_sta) == NET_ESP_STA_ONLINE))
    {
        port_start_tls(now_ms);
    }

    if (s_tls_started != 0u)
    {
        int ts = net_tls_loop(&s_tls, now_ms);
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
    if (s_esp_inited != 0u)
    {
        net_esp_sta_stop(&s_sta, now_ms);
        s_esp_inited = 0u;
    }
    s_need_tls = 0u;
    s_tcp_up = 0u;
    s_reconnect_at_ms = 0u;
    s_inited = 0u;
}

int net_board_port_online(void)
{
    return ((s_tls_started != 0u) && (net_tls_state(&s_tls) == NET_TLS_ESTABLISHED)) ? 1 : 0;
}

int net_board_port_ready(void)
{
    return ((net_board_hello_done(&s_board) != 0) && (net_board_synced(&s_board) != 0) &&
            (s_board.stat_sent != 0u)) ? 1 : 0;
}

uint32_t net_board_port_last_error(void)
{
    return s_last_error;
}

#else /* 未配对占位构建 */

void net_board_port_set_hooks(const net_board_port_hooks_t *hooks) { (void)hooks; }
int net_board_port_init(void) { return -1; }
void net_board_port_loop(uint32_t now_ms) { (void)now_ms; }
void net_board_port_feed_esp(const uint8_t *data, size_t len, uint32_t now_ms)
{
    (void)data; (void)len; (void)now_ms;
}
int net_board_port_time_calibrate_local(uint32_t unix_sec) { (void)unix_sec; return -1; }
void net_board_port_stop(uint32_t now_ms) { (void)now_ms; }
int net_board_port_online(void) { return 0; }
int net_board_port_ready(void) { return 0; }
uint32_t net_board_port_last_error(void) { return 0xFFFFFFFFu; }

#endif
