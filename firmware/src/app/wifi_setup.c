/*
 * wifi_setup.c —— 手机配网主状态机实现。说明见 wifi_setup.h。
 *
 * 纯 C、非阻塞、无动态分配；块首声明 + 块注释（ARMCC5 兼容）。
 * 复用 wifi_setup_at（AP 多连接 AT）、wifi_setup_http（请求/表单/响应头）、
 * wifi_setup_store（AT24C02 A/B 网关存储）、wifi_setup_page（内嵌页面）。
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "wifi_setup.h"
#include "wifi_setup_page.h"

#define WS_EXEC_TIMEOUT_MS    3000u
#define WS_CWJAP_TIMEOUT_MS   20000u
#define WS_RST_WAIT_MS        1500u
#define WS_SEND_CHUNK         1024u
#define WS_SEND_TIMEOUT_MS    3000u
#define WS_MAX_RETRY          1u

/* 仅配网窗口内使用的页面渲染临时缓冲（避免放进 wifi_setup_t）。 */
static char s_page_buf[WIFI_SETUP_RESP_MAX];

/* 防优化清零敏感缓冲。 */
static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len > 0u)
    {
        *p++ = 0u;
        len--;
    }
}

/* ===== KEY3 长按判定 ===== */
void wifi_setup_key_init(wifi_setup_key_t *k, uint32_t hold_ms, uint32_t debounce_ms)
{
    if (k == NULL)
    {
        return;
    }
    memset(k, 0, sizeof(*k));
    k->hold_ms = (hold_ms != 0u) ? hold_ms : WIFI_SETUP_HOLD_MS;
    k->debounce_ms = debounce_ms;
}

int wifi_setup_key_update(wifi_setup_key_t *k, int pressed, uint32_t now_ms)
{
    int p = (pressed != 0) ? 1 : 0;

    if (k == NULL)
    {
        return 0;
    }
    if (k->initialized == 0u)
    {
        k->initialized = 1u;
        k->last_raw = (uint8_t)p;
        k->last_change_ms = now_ms;
        k->stable_pressed = (uint8_t)p;
        if (p != 0)
        {
            k->press_ms = now_ms;
        }
        return 0;
    }
    if ((uint8_t)p != k->last_raw)
    {
        k->last_raw = (uint8_t)p;
        k->last_change_ms = now_ms;
    }
    if ((uint32_t)(now_ms - k->last_change_ms) >= k->debounce_ms)
    {
        if (k->last_raw != k->stable_pressed)
        {
            k->stable_pressed = k->last_raw;
            if (k->stable_pressed != 0u)
            {
                k->press_ms = now_ms;
                k->triggered = 0u;
            }
        }
    }
    if ((k->stable_pressed != 0u) && (k->triggered == 0u) &&
        ((uint32_t)(now_ms - k->press_ms) >= k->hold_ms))
    {
        k->triggered = 1u;
        return 1;
    }
    return 0;
}

/* ===== D1 节奏 ===== */
int wifi_setup_d1_output(wifi_setup_d1_mode_t mode, uint32_t elapsed_ms)
{
    switch (mode)
    {
    case WIFI_SETUP_D1_OFF:
        return 0;
    case WIFI_SETUP_D1_SLOW:
        return (((elapsed_ms / 500u) % 2u) == 0u) ? 1 : 0;
    case WIFI_SETUP_D1_FAST:
        return (((elapsed_ms / 125u) % 2u) == 0u) ? 1 : 0;
    case WIFI_SETUP_D1_FAULT:
        {
            uint32_t within;
            if (elapsed_ms >= 3500u)
            {
                return 0;   /* 2 组完成 → 常灭 */
            }
            within = elapsed_ms % 1750u;   /* 每组 3×250 + 1000 = 1750 */
            if (within < 750u)
            {
                return (((within / 125u) % 2u) == 0u) ? 1 : 0;
            }
            return 0;
        }
    default:
        return 0;
    }
}

int wifi_setup_d1_fault_done(uint32_t elapsed_ms)
{
    return (elapsed_ms >= 3500u) ? 1 : 0;
}

/* ===== 步骤序列 ===== */
typedef enum
{
    SK_LIT = 0,
    SK_CWSAP,
    SK_CWJAP_CUR,
    SK_CWJAP_DEF,
    SK_QUERY,
    SK_CIFSR_STA,
    SK_RST
} ws_sk_t;

typedef struct
{
    ws_sk_t     kind;
    const char *lit;
    const char *verify;
    uint8_t     verify_ssid;
} ws_step_t;

static const ws_step_t s_ap_steps[] =
{
    {SK_LIT, "AT", NULL, 0},
    {SK_LIT, "ATE0", NULL, 0},
    {SK_LIT, "AT+CIPMUX=0", NULL, 0},
    {SK_LIT, "AT+CIPSERVER=0", NULL, 0},
    {SK_LIT, "AT+CIPCLOSE", NULL, 0},
    {SK_LIT, "AT+CWMODE_CUR=2", NULL, 0},
    {SK_CWSAP, NULL, NULL, 0},
    {SK_QUERY, "AT+CWSAP_CUR?", ",3", 0},   /* 核对 WPA2(ecn=3) */
    {SK_LIT, "AT+CIPAP_CUR=\"192.168.4.1\",\"192.168.4.1\",\"255.255.255.0\"", NULL, 0},
    {SK_LIT, "AT+CWDHCP_CUR=0,1", NULL, 0},
    {SK_QUERY, "AT+CIPAP_CUR?", "192.168.4.1", 0},
    {SK_QUERY, "AT+CWDHCP_CUR?", "1", 0},
    {SK_LIT, "AT+CIPMODE=0", NULL, 0},
    {SK_LIT, "AT+CIPDINFO=0", NULL, 0},
    {SK_LIT, "AT+CIPMUX=1", NULL, 0},
    {SK_LIT, "AT+CIPSERVER=1,80", NULL, 0}
};

static const ws_step_t s_trial_replace[] =
{
    {SK_LIT, "AT+CIPSERVER=0", NULL, 0},
    {SK_LIT, "AT+CIPMUX=0", NULL, 0},
    {SK_LIT, "AT+CWMODE_CUR=1", NULL, 0},
    {SK_LIT, "AT+CWDHCP_CUR=1,1", NULL, 0},
    {SK_CWJAP_CUR, NULL, NULL, 0},
    {SK_QUERY, "AT+CWJAP_CUR?", NULL, 1},
    {SK_CIFSR_STA, "AT+CIFSR", NULL, 0}
};

static const ws_step_t s_trial_keep[] =
{
    {SK_LIT, "AT+CIPSERVER=0", NULL, 0},
    {SK_LIT, "AT+CIPMUX=0", NULL, 0},
    {SK_LIT, "AT+CWMODE_CUR=1", NULL, 0},
    {SK_RST, "AT+RST", NULL, 0},
    {SK_CIFSR_STA, "AT+CIFSR", NULL, 0}
};

static const ws_step_t s_commit_replace[] =
{
    {SK_LIT, "AT+CWMODE_DEF=1", NULL, 0},
    {SK_CWJAP_DEF, NULL, NULL, 0},
    {SK_LIT, "AT+CWAUTOCONN=1", NULL, 0},
    {SK_QUERY, "AT+CWJAP?", NULL, 1}
};

static const ws_step_t s_cleanup[] =
{
    {SK_LIT, "AT+CIPCLOSE", NULL, 0},
    {SK_LIT, "AT+CIPSERVER=0", NULL, 0},
    {SK_LIT, "AT+CIPMUX=0", NULL, 0},
    {SK_LIT, "AT+CWMODE_CUR=1", NULL, 0},
    {SK_LIT, "AT+CWAUTOCONN=1", NULL, 0}
};

/* ===== 内部回调 ===== */
static int ws_write(void *ctx, const uint8_t *data, size_t len)
{
    wifi_setup_t *ws = (wifi_setup_t *)ctx;
    if ((ws == NULL) || (ws->cfg.write == NULL))
    {
        return -1;
    }
    return ws->cfg.write(ws->cfg.user, data, len);
}

static int sta_ip_nonzero(const wifi_setup_t *ws)
{
    return (ws->sta_ip[0] != '\0') && (strcmp(ws->sta_ip, "0.0.0.0") != 0);
}

static void ws_handle_conn_urc(wifi_setup_t *ws, const char *line)
{
    const char *p = line;
    uint8_t id = 0u;
    int has_id = 0;

    while ((*p >= '0') && (*p <= '9'))
    {
        id = (uint8_t)((id * 10u) + (uint32_t)(*p - '0'));
        p++;
        has_id = 1;
    }
    if (*p == ',')
    {
        p++;
    }
    if (strcmp(p, "CONNECT") == 0)
    {
        if ((ws->have_client == 0u) && (ws->resp_active == 0u))
        {
            ws->have_client = 1u;
            ws->client_link = (has_id != 0) ? id : 0u;
            ws->conn_start_ms = ws->now_ms;
            wifi_setup_http_reset(&ws->http);
        }
    }
    else if (strcmp(p, "CLOSED") == 0)
    {
        if ((has_id == 0) || (id == ws->client_link))
        {
            ws->have_client = 0u;
            ws->busy_client = 0u;
        }
    }
}

static void ws_on_line(void *ctx, const char *line)
{
    wifi_setup_t *ws = (wifi_setup_t *)ctx;
    size_t cur;
    size_t ll;

    if (ws == NULL)
    {
        return;
    }
    /* 累积查询文本（用于回查校验），带边界。 */
    cur = strlen(ws->query_text);
    ll = strlen(line);
    if ((cur + ll + 2u) < sizeof(ws->query_text))
    {
        if (cur != 0u) { ws->query_text[cur++] = '\n'; }
        memcpy(&ws->query_text[cur], line, ll);
        ws->query_text[cur + ll] = '\0';
    }
    /* 解析 STA IP */
    {
        static const char tag[] = "+CIFSR:STAIP,\"";
        size_t tag_len = sizeof(tag) - 1u;
        if (strncmp(line, tag, tag_len) == 0)
        {
            size_t i = 0u;
            const char *q = line + tag_len;
            while ((q[i] != '\0') && (q[i] != '"') && (i < sizeof(ws->sta_ip) - 1u))
            {
                ws->sta_ip[i] = q[i];
                i++;
            }
            ws->sta_ip[i] = '\0';
        }
    }
    ws_handle_conn_urc(ws, line);
}

static void ws_on_cmd_done(void *ctx, int ok)
{
    wifi_setup_t *ws = (wifi_setup_t *)ctx;
    if (ws == NULL)
    {
        return;
    }
    ws->at_done = 1u;
    ws->at_ok = (ok != 0) ? 1u : 0u;
}

static size_t ws_on_ipd(void *ctx, uint8_t link_id, const uint8_t *data, size_t len)
{
    wifi_setup_t *ws = (wifi_setup_t *)ctx;
    if ((ws == NULL) || (data == NULL) || (len == 0u))
    {
        return 0u;
    }
    if ((ws->phase != WS_PHASE_READY) && (ws->phase != WS_PHASE_SENDING))
    {
        return len;   /* 非服务阶段：丢弃 */
    }
    if (ws->resp_active != 0u)
    {
        return len;   /* 正在发送响应：忽略后续 */
    }
    if (ws->have_client == 0u)
    {
        ws->have_client = 1u;
        ws->client_link = link_id;
        ws->conn_start_ms = ws->now_ms;
        wifi_setup_http_reset(&ws->http);
    }
    if (link_id != ws->client_link)
    {
        return len;   /* 其它连接：忙，忽略 */
    }
    wifi_setup_http_feed(&ws->http, data, len, ws->now_ms);
    return len;
}

/* ===== 状态切换辅助 ===== */
static void set_d1(wifi_setup_t *ws, wifi_setup_d1_mode_t mode, uint32_t now_ms)
{
    if (ws->d1_mode != mode)
    {
        ws->d1_mode = mode;
        ws->d1_t0 = now_ms;
    }
}

static void reset_steps(wifi_setup_t *ws)
{
    ws->step_idx = 0;
    ws->waiting = 0u;
    ws->at_done = 0u;
    ws->at_ok = 0u;
    ws->hold_active = 0u;
    ws->query_text[0] = '\0';
    ws->sta_ip[0] = '\0';
}

static void ws_finish(wifi_setup_t *ws, uint32_t now_ms);

static void enter_cleanup(wifi_setup_t *ws, uint32_t now_ms)
{
    reset_steps(ws);
    ws->resp_active = 0u;
    wifi_setup_at_abort(&ws->at);
    wifi_setup_at_reset_parser(&ws->at);
    ws->phase = WS_PHASE_CLEANUP;
    set_d1(ws, WIFI_SETUP_D1_OFF, now_ms);
}

static int gen_token(wifi_setup_t *ws)
{
    uint8_t raw[16];
    static const char hexd[] = "0123456789abcdef";
    size_t i;

    if (ws->cfg.rng == NULL)
    {
        return -1;
    }
    if (ws->cfg.rng(ws->cfg.user, raw, sizeof(raw)) != 0)
    {
        return -1;
    }
    for (i = 0u; i < sizeof(raw); i++)
    {
        ws->token[i * 2u] = hexd[(raw[i] >> 4) & 0x0Fu];
        ws->token[i * 2u + 1u] = hexd[raw[i] & 0x0Fu];
    }
    ws->token[WIFI_SETUP_TOKEN_HEX_LEN] = '\0';
    ws->token_valid = 1u;
    ws->token_used = 0u;
    return 0;
}

static void load_old_config(wifi_setup_t *ws)
{
    wifi_setup_cfg_rec_t rec;

    ws->have_old_config = 0u;
    if (wifi_setup_store_load(&ws->store, &rec) == WIFI_SETUP_STORE_OK)
    {
        ws->have_old_config = 1u;
        ws->old_ip[0] = rec.ipv4[0];
        ws->old_ip[1] = rec.ipv4[1];
        ws->old_ip[2] = rec.ipv4[2];
        ws->old_ip[3] = rec.ipv4[3];
        ws->old_port = rec.port;
    }
}

static int start_provisioning(wifi_setup_t *ws, uint32_t now_ms)
{
    if (gen_token(ws) != 0)
    {
        return -1;   /* RNG 缺失/失败：拒绝启动服务 */
    }
    ws->window_deadline_ms = now_ms + WIFI_SETUP_WINDOW_MS;
    ws->trigger_ms = now_ms;
    ws->last_result[0] = '\0';
    ws->seq_retry = 0u;
    ws->result = WIFI_SETUP_RESULT_NONE;
    load_old_config(ws);
    reset_steps(ws);
    wifi_setup_at_abort(&ws->at);
    wifi_setup_at_reset_parser(&ws->at);
    ws->phase = WS_PHASE_AP_BUILD;
    set_d1(ws, WIFI_SETUP_D1_SLOW, now_ms);
    if (ws->cfg.on_owner != NULL)
    {
        ws->cfg.on_owner(ws->cfg.user, WIFI_SETUP_OWNER_SETUP);
    }
    return 0;
}

static int restart_ap(wifi_setup_t *ws, uint32_t now_ms)
{
    if (gen_token(ws) != 0)
    {
        return -1;
    }
    strncpy(ws->last_result, "上次试连失败，请检查后重试", sizeof(ws->last_result) - 1u);
    ws->last_result[sizeof(ws->last_result) - 1u] = '\0';
    ws->seq_retry = 0u;
    reset_steps(ws);
    wifi_setup_at_abort(&ws->at);
    wifi_setup_at_reset_parser(&ws->at);
    ws->phase = WS_PHASE_AP_BUILD;
    set_d1(ws, WIFI_SETUP_D1_SLOW, now_ms);
    return 0;
}

/* ===== 命令步进 ===== */
static int issue_step(wifi_setup_t *ws, const ws_step_t *s, uint32_t now_ms)
{
    uint32_t to = WS_EXEC_TIMEOUT_MS;
    int rc;

    if (s->kind == SK_CWJAP_CUR)
    {
        rc = wifi_setup_at_cwjap(&ws->at, 0, ws->pending_ssid, ws->pending_pw, now_ms, WS_CWJAP_TIMEOUT_MS);
    }
    else if (s->kind == SK_CWJAP_DEF)
    {
        rc = wifi_setup_at_cwjap(&ws->at, 1, ws->pending_ssid, ws->pending_pw, now_ms, WS_CWJAP_TIMEOUT_MS);
    }
    else if (s->kind == SK_CWSAP)
    {
        rc = wifi_setup_at_cwsap(&ws->at, ws->ap_ssid, ws->ap_pwd, 6, 3, now_ms, WS_EXEC_TIMEOUT_MS);
    }
    else
    {
        rc = wifi_setup_at_exec(&ws->at, s->lit, now_ms, to);
    }
    return (rc == WSA_OK) ? 0 : -1;
}

/* 返回 0=RUNNING,1=DONE,2=FAIL */
static int advance_sequence(wifi_setup_t *ws, const ws_step_t *steps, int count, uint32_t now_ms)
{
    const ws_step_t *s;

    if (ws->waiting != 0u)
    {
        if (ws->at_done == 0u)
        {
            return 0;
        }
        ws->waiting = 0u;
        ws->at_done = 0u;
        if (ws->at_ok == 0u)
        {
            return 2;
        }
        s = &steps[ws->step_idx];
        if ((s->verify != NULL) && (strstr(ws->query_text, s->verify) == NULL))
        {

            return 2;
        }
        if ((s->verify_ssid != 0u) && (strstr(ws->query_text, ws->pending_ssid) == NULL))
        {
            return 2;
        }
        if ((s->kind == SK_CIFSR_STA) && (sta_ip_nonzero(ws) == 0))
        {
            return 2;
        }
        if (s->kind == SK_RST)
        {
            ws->hold_active = 1u;
            ws->hold_until_ms = now_ms + WS_RST_WAIT_MS;
        }
        ws->step_idx++;
        if (ws->step_idx >= count)
        {
            return 1;
        }
    }
    if (ws->hold_active != 0u)
    {
        if ((int32_t)(now_ms - ws->hold_until_ms) < 0)
        {
            return 0;
        }
        ws->hold_active = 0u;
    }
    ws->query_text[0] = '\0';
    if (issue_step(ws, &steps[ws->step_idx], now_ms) != 0)
    {
        return 2;
    }
    ws->waiting = 1u;
    return 0;
}

/* ===== HTTP 处理 ===== */
static void ws_begin_response(wifi_setup_t *ws, size_t len, uint8_t action)
{
    ws->resp_len = len;
    ws->resp_off = 0u;
    ws->resp_link = ws->client_link;
    ws->resp_active = 1u;
    ws->resp_closing = 0u;
    ws->pending_action = action;
    ws->phase = WS_PHASE_SENDING;
}

static void ws_build_simple(wifi_setup_t *ws, int status, const char *body, uint8_t action)
{
    size_t bl = strlen(body);
    size_t hl = wifi_setup_http_build_head(ws->resp_buf, sizeof(ws->resp_buf), status,
                                           "text/plain; charset=utf-8", bl);
    if (hl == 0u)
    {
        hl = 0u;
        bl = 0u;
    }
    if ((hl + bl) < sizeof(ws->resp_buf))
    {
        memcpy(&ws->resp_buf[hl], body, bl);
    }
    ws_begin_response(ws, hl + bl, action);
}

static void ws_handle_request(wifi_setup_t *ws, uint32_t now_ms)
{
    wshp_request_t req;
    int status = wifi_setup_http_parse(&ws->http, &req);

    if (status != 0)
    {
        if (status == 413)
        {
            ws_build_simple(ws, 413, "Payload Too Large", 0u);
        }
        else
        {
            ws_build_simple(ws, 400, "Bad Request", 0u);
        }
        return;
    }
    if (req.method == WSHP_METHOD_GET)
    {
        size_t plen;
        size_t hlen;
        plen = wifi_setup_page_render(s_page_buf, sizeof(s_page_buf), ws->token, ws->ap_ssid,
                                      (ws->have_old_config != 0u) ? 1 : 0, ws->last_result);
        if (plen == 0u)
        {
            ws_build_simple(ws, 500, "Internal Error", 0u);
            return;
        }
        hlen = wifi_setup_http_build_head(ws->resp_buf, sizeof(ws->resp_buf), 200,
                                          "text/html; charset=utf-8", plen);
        if ((hlen == 0u) || ((hlen + plen) > sizeof(ws->resp_buf)))
        {
            ws_build_simple(ws, 500, "Internal Error", 0u);
            return;
        }
        memcpy(&ws->resp_buf[hlen], s_page_buf, plen);
        ws_begin_response(ws, hlen + plen, 0u);
        return;
    }
    /* POST */
    if (strcmp(req.path, "/cancel") == 0)
    {
        if ((ws->token_valid == 0u) || (strcmp(req.token, ws->token) != 0))
        {
            ws_build_simple(ws, 403, "Forbidden", 0u);
            return;
        }
        ws_build_simple(ws, 200, "OK", 2u);   /* action=cancel */
        return;
    }
    /* /configure */
    if ((ws->token_valid == 0u) || (ws->token_used != 0u) ||
        (strcmp(req.token, ws->token) != 0) ||
        ((int32_t)(now_ms - ws->window_deadline_ms) >= 0))
    {
        ws_build_simple(ws, 403, "Forbidden", 0u);
        return;
    }
    if (strcmp(req.mode, "keep") == 0)
    {
        if (ws->have_old_config == 0u)
        {
            ws_build_simple(ws, 409, "Conflict", 0u);
            return;
        }
        ws->pending_mode_keep = 1u;
        ws->pending_ssid[0] = '\0';
        ws->pending_pw[0] = '\0';
    }
    else
    {
        ws->pending_mode_keep = 0u;
        strncpy(ws->pending_ssid, req.ssid, sizeof(ws->pending_ssid) - 1u);
        ws->pending_ssid[sizeof(ws->pending_ssid) - 1u] = '\0';
        strncpy(ws->pending_pw, req.password, sizeof(ws->pending_pw) - 1u);
        ws->pending_pw[sizeof(ws->pending_pw) - 1u] = '\0';
    }
    {
        uint8_t ip[4];
        uint16_t port = 0u;
        if ((wifi_setup_http_parse_ipv4(req.gw_host, ip) != 0) ||
            (wifi_setup_http_parse_port(req.port_str, &port) != 0))
        {
            ws_build_simple(ws, 400, "Bad Request", 0u);
            return;
        }
        ws->pending_ip[0] = ip[0];
        ws->pending_ip[1] = ip[1];
        ws->pending_ip[2] = ip[2];
        ws->pending_ip[3] = ip[3];
        ws->pending_port = port;
    }
    ws->token_used = 1u;   /* 一次性 token 消费 */
    ws_build_simple(ws, 202, "", 1u);   /* action=configure */
}

static void finalize_after_response(wifi_setup_t *ws, uint32_t now_ms)
{
    uint8_t action = ws->pending_action;

    ws->pending_action = 0u;
    ws->have_client = 0u;
    ws->busy_client = 0u;
    wifi_setup_http_reset(&ws->http);

    if (action == 1u)
    {
        reset_steps(ws);
        ws->phase = WS_PHASE_TRIAL;
        set_d1(ws, WIFI_SETUP_D1_SLOW, now_ms);
    }
    else if (action == 2u)
    {
        ws->result = WIFI_SETUP_RESULT_CANCELLED;
        enter_cleanup(ws, now_ms);
    }
    else
    {
        ws->phase = WS_PHASE_READY;
    }
}

static void drive_sender(wifi_setup_t *ws, uint32_t now_ms)
{
    if (ws->resp_active == 0u)
    {
        ws->phase = WS_PHASE_READY;
        return;
    }
    if (ws->waiting != 0u)
    {
        if (ws->at_done == 0u)
        {
            return;
        }
        ws->waiting = 0u;
        ws->at_done = 0u;
        if (ws->resp_closing != 0u)
        {
            ws->resp_closing = 0u;
            ws->resp_active = 0u;
            finalize_after_response(ws, now_ms);
            return;
        }
        if (ws->at_ok == 0u)
        {
            ws->resp_active = 0u;   /* 发送失败：放弃本次响应 */
            finalize_after_response(ws, now_ms);
            return;
        }
        ws->resp_off += ws->resp_chunk;
        if (ws->resp_off >= ws->resp_len)
        {
            char cb[24];
            size_t pos = 0u;
            /* 构造并发送 AT+CIPCLOSE=<link> */
            cb[pos++] = 'A'; cb[pos++] = 'T'; cb[pos++] = '+';
            cb[pos++] = 'C'; cb[pos++] = 'I'; cb[pos++] = 'P';
            cb[pos++] = 'C'; cb[pos++] = 'L'; cb[pos++] = 'O';
            cb[pos++] = 'S'; cb[pos++] = 'E'; cb[pos++] = '=';
            cb[pos++] = (char)('0' + (ws->resp_link % 10u));
            cb[pos] = '\0';
            if (wifi_setup_at_exec(&ws->at, cb, now_ms, WS_EXEC_TIMEOUT_MS) != WSA_OK)
            {
                ws->resp_active = 0u;
                finalize_after_response(ws, now_ms);
                return;
            }
            ws->resp_closing = 1u;
            ws->waiting = 1u;
            return;
        }
    }
    /* 发送下一块 */
    if ((ws->resp_closing == 0u) && (ws->resp_off < ws->resp_len))
    {
        size_t remain = ws->resp_len - ws->resp_off;
        size_t chunk = (remain > WS_SEND_CHUNK) ? WS_SEND_CHUNK : remain;
        ws->resp_chunk = chunk;
        if (wifi_setup_at_send(&ws->at, ws->resp_link,
                               (const uint8_t *)&ws->resp_buf[ws->resp_off], chunk,
                               now_ms, WS_SEND_TIMEOUT_MS) != WSA_OK)
        {
            ws->resp_active = 0u;
            finalize_after_response(ws, now_ms);
            return;
        }
        ws->waiting = 1u;
    }
}

/* ===== 试连 / 固化 / 收尾 ===== */
static void fill_out_gateway(wifi_setup_t *ws)
{
    size_t pos = 0u;
    uint8_t i;
    for (i = 0u; i < 4u; i++)
    {
        uint8_t v = ws->pending_ip[i];
        char tmp[3];
        size_t n = 0u;
        if (v == 0u) { tmp[n++] = '0'; }
        else
        {
            char rev[3];
            size_t r = 0u;
            while (v > 0u) { rev[r++] = (char)('0' + (v % 10u)); v = (uint8_t)(v / 10u); }
            while (r > 0u) { tmp[n++] = rev[--r]; }
        }
        while ((n > 0u) && ((pos + 1u) < sizeof(ws->out_gateway_host)))
        {
            ws->out_gateway_host[pos++] = tmp[0];
            /* 逐个搬移 */
            {
                size_t k;
                for (k = 0u; k + 1u < n; k++) { tmp[k] = tmp[k + 1u]; }
                n--;
            }
        }
        if (i < 3u) { if ((pos + 1u) < sizeof(ws->out_gateway_host)) { ws->out_gateway_host[pos++] = '.'; } }
    }
    ws->out_gateway_host[pos] = '\0';
    ws->out_gateway_port = ws->pending_port;
    ws->out_network_configured = 1u;
    ws->out_have_gateway = 1u;
}

static void do_save_and_finish(wifi_setup_t *ws, uint32_t now_ms)
{
    uint32_t seq = 0u;
    int rc;

    if ((int32_t)(now_ms - ws->window_deadline_ms) >= 0)
    {
        ws->result = WIFI_SETUP_RESULT_TIMEOUT;
        enter_cleanup(ws, now_ms);
        return;
    }
    rc = wifi_setup_store_save(&ws->store, ws->pending_ip, ws->pending_port, 1u, &seq);
    if (rc == WIFI_SETUP_STORE_OK)
    {
        ws->result = (ws->pending_mode_keep != 0u) ? WIFI_SETUP_RESULT_GATEWAY_SAVED
                                                   : WIFI_SETUP_RESULT_NEW_SAVED;
    }
    else
    {
        /* ESP 已写入而网关未保存：单独报告，保留旧有效槽。 */
        ws->result = WIFI_SETUP_RESULT_EEPROM_FAILED;
    }
    fill_out_gateway(ws);
    enter_cleanup(ws, now_ms);
}

static void handle_trial_fail(wifi_setup_t *ws, uint32_t now_ms)
{
    if ((int32_t)(now_ms - ws->window_deadline_ms) < 0)
    {
        if (restart_ap(ws, now_ms) != 0)
        {
            ws->result = WIFI_SETUP_RESULT_AP_FAILED;
            ws->phase = WS_PHASE_FAULT;
            set_d1(ws, WIFI_SETUP_D1_FAULT, now_ms);
        }
    }
    else
    {
        ws->result = WIFI_SETUP_RESULT_TIMEOUT;
        enter_cleanup(ws, now_ms);
    }
}

static void ws_finish(wifi_setup_t *ws, uint32_t now_ms)
{
    (void)now_ms;
    set_d1(ws, WIFI_SETUP_D1_OFF, ws->now_ms);
    if ((ws->cfg.led_set != NULL))
    {
        ws->cfg.led_set(ws->cfg.user, 0);
    }
    ws->phase = WS_PHASE_DONE;
    if (ws->cfg.on_owner != NULL)
    {
        ws->cfg.on_owner(ws->cfg.user, WIFI_SETUP_OWNER_STA);
    }
    if (ws->cfg.on_done != NULL)
    {
        ws->cfg.on_done(ws->cfg.user, (int)ws->result);
    }
    secure_zero(ws->token, sizeof(ws->token));
    secure_zero(ws->pending_ssid, sizeof(ws->pending_ssid));
    secure_zero(ws->pending_pw, sizeof(ws->pending_pw));
    ws->token_valid = 0u;
}

/* ===== 对外接口 ===== */
int wifi_setup_init(wifi_setup_t *ws, const wifi_setup_cfg_t *cfg)
{
    wsa_io_t io;

    if ((ws == NULL) || (cfg == NULL) || (cfg->write == NULL))
    {
        return -1;
    }
    if ((cfg->ap_ssid == NULL) || (cfg->ap_password == NULL) || (cfg->rng == NULL))
    {
        return -1;   /* 热点凭据/RNG 未预置：拒绝启动 */
    }
    if (wifi_setup_http_validate_ssid(cfg->ap_ssid) != 0)
    {
        return -1;
    }
    if (wifi_setup_http_validate_password(cfg->ap_password) != 0)
    {
        return -1;
    }
    memset(ws, 0, sizeof(*ws));
    ws->cfg = *cfg;
    strncpy(ws->ap_ssid, cfg->ap_ssid, sizeof(ws->ap_ssid) - 1u);
    ws->ap_ssid[sizeof(ws->ap_ssid) - 1u] = '\0';
    strncpy(ws->ap_pwd, cfg->ap_password, sizeof(ws->ap_pwd) - 1u);
    ws->ap_pwd[sizeof(ws->ap_pwd) - 1u] = '\0';

    wifi_setup_key_init(&ws->key, WIFI_SETUP_HOLD_MS, WIFI_SETUP_KEY_DEBOUNCE_MS);
    wifi_setup_http_init(&ws->http, NULL, NULL);
    if (wifi_setup_store_init(&ws->store, cfg->store_bus, cfg->store_ctx, cfg->store_confirmed) !=
        WIFI_SETUP_STORE_OK)
    {
        return -1;
    }
    memset(&io, 0, sizeof(io));
    io.write = ws_write;
    io.on_line = ws_on_line;
    io.on_cmd_done = ws_on_cmd_done;
    io.on_ipd = ws_on_ipd;
    if (wifi_setup_at_init(&ws->at, &io, ws) != WSA_OK)
    {
        return -1;
    }
    ws->phase = WS_PHASE_IDLE;
    ws->d1_mode = WIFI_SETUP_D1_OFF;
    ws->d1_last = 0;
    return 0;
}

void wifi_setup_feed(wifi_setup_t *ws, const uint8_t *data, size_t len, uint32_t now_ms)
{
    if ((ws == NULL) || (data == NULL) || (len == 0u))
    {
        return;
    }
    ws->now_ms = now_ms;
    wifi_setup_at_feed(&ws->at, data, len, now_ms);
}

void wifi_setup_key_sample(wifi_setup_t *ws, int pressed, uint32_t now_ms)
{
    int trig;

    if (ws == NULL)
    {
        return;
    }
    ws->now_ms = now_ms;
    trig = wifi_setup_key_update(&ws->key, pressed, now_ms);
    if (trig == 0)
    {
        return;
    }
    if (ws->phase == WS_PHASE_IDLE)
    {
        (void)start_provisioning(ws, now_ms);
    }
    else if (ws->phase == WS_PHASE_READY)
    {
        ws->result = WIFI_SETUP_RESULT_CANCELLED;
        enter_cleanup(ws, now_ms);
    }
    else if ((ws->phase == WS_PHASE_AP_BUILD) || (ws->phase == WS_PHASE_SENDING) ||
             (ws->phase == WS_PHASE_TRIAL) || (ws->phase == WS_PHASE_COMMIT))
    {
        /* 长按强制中止并重新开配网入口（新窗口） */
        ws->window_deadline_ms = now_ms + WIFI_SETUP_WINDOW_MS;
        ws->trigger_ms = now_ms;
        if (restart_ap(ws, now_ms) != 0)
        {
            ws->result = WIFI_SETUP_RESULT_AP_FAILED;
            ws->phase = WS_PHASE_FAULT;
            set_d1(ws, WIFI_SETUP_D1_FAULT, now_ms);
        }
    }
}

void wifi_setup_loop(wifi_setup_t *ws, uint32_t now_ms)
{
    int r;

    if ((ws == NULL) || (ws->phase == WS_PHASE_IDLE) || (ws->phase == WS_PHASE_DONE))
    {
        return;
    }
    ws->now_ms = now_ms;

    /* D1 输出 */
    if (ws->cfg.led_set != NULL)
    {
        int lvl = wifi_setup_d1_output(ws->d1_mode, (uint32_t)(now_ms - ws->d1_t0));
        if (lvl != ws->d1_last)
        {
            ws->d1_last = lvl;
            ws->cfg.led_set(ws->cfg.user, lvl);
        }
    }

    wifi_setup_at_tick(&ws->at, now_ms);

    /* 窗口到期（AP 建链/就绪/试连/固化阶段） */
    if (((ws->phase == WS_PHASE_AP_BUILD) || (ws->phase == WS_PHASE_READY) ||
         (ws->phase == WS_PHASE_SENDING) || (ws->phase == WS_PHASE_TRIAL) ||
         (ws->phase == WS_PHASE_COMMIT)) &&
        ((int32_t)(now_ms - ws->window_deadline_ms) >= 0))
    {
        ws->result = WIFI_SETUP_RESULT_TIMEOUT;
        enter_cleanup(ws, now_ms);
    }

    switch (ws->phase)
    {
    case WS_PHASE_AP_BUILD:
        r = advance_sequence(ws, s_ap_steps, (int)(sizeof(s_ap_steps) / sizeof(s_ap_steps[0])), now_ms);
        if (r == 1)
        {
            reset_steps(ws);
            ws->phase = WS_PHASE_READY;
            set_d1(ws, WIFI_SETUP_D1_FAST, now_ms);
        }
        else if (r == 2)
        {
            ws->seq_retry++;
            if (ws->seq_retry <= WS_MAX_RETRY)
            {
                wifi_setup_at_abort(&ws->at);
                wifi_setup_at_reset_parser(&ws->at);
                reset_steps(ws);
            }
            else
            {
                ws->result = WIFI_SETUP_RESULT_AP_FAILED;
                ws->phase = WS_PHASE_FAULT;
                set_d1(ws, WIFI_SETUP_D1_FAULT, now_ms);
            }
        }
        break;

    case WS_PHASE_READY:
        if ((ws->have_client != 0u) && (ws->resp_active == 0u))
        {
            if (ws->http.parser.state == WSHP_STATE_DONE)
            {
                ws_handle_request(ws, now_ms);
            }
            else if (ws->http.parser.state == WSHP_STATE_ERROR)
            {
                int st = ws->http.parser.status;
                ws_build_simple(ws, (st == 413) ? 413 : 400,
                                (st == 413) ? "Payload Too Large" : "Bad Request", 0u);
            }
            else if ((uint32_t)(now_ms - ws->conn_start_ms) > WSHP_TIMEOUT_MS)
            {
                ws_build_simple(ws, 400, "Bad Request", 0u);
            }
        }
        break;

    case WS_PHASE_SENDING:
        drive_sender(ws, now_ms);
        break;

    case WS_PHASE_TRIAL:
        {
            const ws_step_t *steps = (ws->pending_mode_keep != 0u) ? s_trial_keep : s_trial_replace;
            int count = (ws->pending_mode_keep != 0u)
                        ? (int)(sizeof(s_trial_keep) / sizeof(s_trial_keep[0]))
                        : (int)(sizeof(s_trial_replace) / sizeof(s_trial_replace[0]));
            r = advance_sequence(ws, steps, count, now_ms);
            if (r == 1)
            {
                if (ws->pending_mode_keep != 0u)
                {
                    do_save_and_finish(ws, now_ms);   /* keep：仅写网关 */
                }
                else
                {
                    reset_steps(ws);
                    ws->phase = WS_PHASE_COMMIT;
                }
            }
            else if (r == 2)
            {
                handle_trial_fail(ws, now_ms);
            }
        }
        break;

    case WS_PHASE_COMMIT:
        r = advance_sequence(ws, s_commit_replace,
                             (int)(sizeof(s_commit_replace) / sizeof(s_commit_replace[0])), now_ms);
        if (r == 1)
        {
            do_save_and_finish(ws, now_ms);
        }
        else if (r == 2)
        {
            handle_trial_fail(ws, now_ms);
        }
        break;

    case WS_PHASE_FAULT:
        if (wifi_setup_d1_fault_done((uint32_t)(now_ms - ws->d1_t0)) != 0)
        {
            ws_finish(ws, now_ms);
        }
        break;

    case WS_PHASE_CLEANUP:
        r = advance_sequence(ws, s_cleanup,
                             (int)(sizeof(s_cleanup) / sizeof(s_cleanup[0])), now_ms);
        if ((r == 1) || (r == 2))
        {
            ws_finish(ws, now_ms);   /* 收尾尽力而为，失败也交还 */
        }
        break;

    default:
        break;
    }
}

void wifi_setup_abort(wifi_setup_t *ws, uint32_t now_ms)
{
    if ((ws == NULL) || (ws->phase == WS_PHASE_IDLE) || (ws->phase == WS_PHASE_DONE))
    {
        return;
    }
    ws->result = WIFI_SETUP_RESULT_CANCELLED;
    enter_cleanup(ws, now_ms);
}

ws_phase_t wifi_setup_phase(const wifi_setup_t *ws)
{
    return (ws != NULL) ? ws->phase : WS_PHASE_IDLE;
}

int wifi_setup_get_gateway(const wifi_setup_t *ws, char *host, size_t host_cap,
                           uint16_t *port, uint8_t *network_configured)
{
    if ((ws == NULL) || (ws->out_have_gateway == 0u))
    {
        return 0;
    }
    if ((host != NULL) && (host_cap > 0u))
    {
        strncpy(host, ws->out_gateway_host, host_cap - 1u);
        host[host_cap - 1u] = '\0';
    }
    if (port != NULL)
    {
        *port = ws->out_gateway_port;
    }
    if (network_configured != NULL)
    {
        *network_configured = ws->out_network_configured;
    }
    return 1;
}