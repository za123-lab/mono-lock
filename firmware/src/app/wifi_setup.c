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
#define WIFI_SETUP_PAGE_STREAM_ONLY 1   /* 固件只用 length + render_range 流式发送 */
#include "wifi_setup_page.h"

#define WS_EXEC_TIMEOUT_MS    3000u
#define WS_CWJAP_TIMEOUT_MS   20000u
#define WS_RST_WAIT_MS        1500u
#define WS_SEND_CHUNK         WIFI_SETUP_SEND_CHUNK
#define WS_SEND_TIMEOUT_MS    3000u
#define WS_MAX_RETRY          1u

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

/* KEY3 极性：bsp_keys_read_raw() 按下(低电平)对应置位，故 bi3 按下为 !=0。 */
int wifi_setup_key3_pressed(uint32_t raw_keys)
{
    return ((raw_keys & 0x08u) != 0u) ? 1 : 0;
}

/* ===== 步骤序列 ===== */
typedef enum
{
    SK_LIT = 0,
    SK_LIT_OPT,      /* 尽力而为命令：ERROR/超时不视为失败（清理旧状态等幂等操作） */
    SK_CWSAP,
    SK_CWSAP_DEF,    /* 预置受保护默认热点（防 CWMODE=2 瞬间启用出厂开放 AP），失败不致命 */
    SK_CWJAP_CUR,
    SK_CWJAP_DEF,
    SK_QUERY,
    SK_CIFSR_STA,
    SK_RST
} ws_sk_t;

/* 回查严格字段校验种类（解析具体字段精确比较，禁止子串误判）。 */
typedef enum
{
    V_NONE = 0,
    V_CWSAP_WPA2,      /* +CWSAP_CUR:"ssid","pwd",<ch>,<ecn> 且 ch 1..13、ecn==3 */
    V_CIPAP_APIP,      /* +CIPAP_CUR:...ip:"192.168.4.1"... */
    V_CWDHCP_AP,       /* +CWDHCP_CUR:1 */
    V_CWJAP_CUR_SSID,  /* +CWJAP_CUR:"<ssid>" 精确等于待连 SSID */
    V_CWJAP_DEF_SSID   /* +CWJAP:"<ssid>"（默认）精确等于待连 SSID */
} ws_verify_t;

typedef struct
{
    ws_sk_t     kind;
    const char *lit;
    ws_verify_t verify;
} ws_step_t;

/* 可选步骤：失败（ERROR/超时）不中止序列，也不计入收尾失败。 */
static int step_optional(const ws_step_t *s)
{
    return ((s->kind == SK_LIT_OPT) || (s->kind == SK_CWSAP_DEF)) ? 1 : 0;
}

/*
 * AP 建链顺序（AT 1.2.0.0 / SDK 1.5.4.1 兼容）：
 *   1) 先幂等清理旧监听/连接（未开服务或无连接时 ERROR 容忍）；
 *   2) 切 AP 模式前用 CWSAP_DEF 预置“受保护默认热点”：避免 CWMODE_CUR=2 瞬间启用
 *      出厂默认开放 AP（docs/26 §3）；该命令在部分旧 AT 需 AP 模式才生效，失败容忍，
 *      随后立即用 CWSAP_CUR + 回查确认 WPA2 后才开 HTTP 服务；
 *   3) 核对加密（ecn==3）、AP IP(192.168.4.1)、DHCP 后再开多连接与 80 监听。
 */
static const ws_step_t s_ap_steps[] =
{
    {SK_LIT, "AT", V_NONE},
    {SK_LIT, "ATE0", V_NONE},
    {SK_LIT_OPT, "AT+CWAUTOCONN=0", V_NONE},  /* 进配网先禁用 ESP 自动重连，避免自连旧网抢占 AP（失败容忍） */
    {SK_LIT_OPT, "AT+CWQAP", V_NONE},         /* 断开 ESP 当前 STA 连接（可能残留旧网），失败容忍 */
    {SK_LIT_OPT, "AT+CIPSERVER=0", V_NONE},
    {SK_LIT_OPT, "AT+CIPCLOSE", V_NONE},
    {SK_LIT, "AT+CIPMUX=0", V_NONE},
    {SK_CWSAP_DEF, NULL, V_NONE},
    {SK_LIT, "AT+CWMODE_CUR=2", V_NONE},
    {SK_CWSAP, NULL, V_NONE},
    {SK_QUERY, "AT+CWSAP_CUR?", V_CWSAP_WPA2},
    {SK_LIT, "AT+CIPAP_CUR=\"192.168.4.1\",\"192.168.4.1\",\"255.255.255.0\"", V_NONE},
    {SK_LIT, "AT+CWDHCP_CUR=0,1", V_NONE},
    {SK_QUERY, "AT+CIPAP_CUR?", V_CIPAP_APIP},
    {SK_QUERY, "AT+CWDHCP_CUR?", V_CWDHCP_AP},
    {SK_LIT, "AT+CIPMODE=0", V_NONE},
    {SK_LIT, "AT+CIPDINFO=0", V_NONE},
    {SK_LIT, "AT+CIPMUX=1", V_NONE},
    {SK_LIT, "AT+CIPSERVER=1,80", V_NONE}
};

static const ws_step_t s_trial_replace[] =
{
    {SK_LIT, "AT+CIPSERVER=0", V_NONE},
    {SK_LIT, "AT+CIPMUX=0", V_NONE},
    {SK_LIT, "AT+CWMODE_CUR=1", V_NONE},
    {SK_LIT, "AT+CWDHCP_CUR=1,1", V_NONE},
    {SK_CWJAP_CUR, NULL, V_NONE},
    {SK_QUERY, "AT+CWJAP_CUR?", V_CWJAP_CUR_SSID},
    {SK_CIFSR_STA, "AT+CIFSR", V_NONE}
};

static const ws_step_t s_trial_keep[] =
{
    {SK_LIT, "AT+CIPSERVER=0", V_NONE},
    {SK_LIT, "AT+CIPMUX=0", V_NONE},
    {SK_LIT, "AT+CWMODE_CUR=1", V_NONE},
    {SK_RST, "AT+RST", V_NONE},
    {SK_CIFSR_STA, "AT+CIFSR", V_NONE}
};

static const ws_step_t s_commit_replace[] =
{
    {SK_LIT, "AT+CWMODE_DEF=1", V_NONE},
    {SK_CWJAP_DEF, NULL, V_NONE},
    {SK_LIT, "AT+CWAUTOCONN=1", V_NONE},
    {SK_QUERY, "AT+CWJAP?", V_CWJAP_DEF_SSID},
    {SK_CIFSR_STA, "AT+CIFSR", V_NONE}   /* 固化后复核实际连接 IP 非零 */
};

/* 收尾：逐条尽力而为，最后 AT+RST 复位并 AT 复核模块是否响应。 */
static const ws_step_t s_cleanup[] =
{
    {SK_LIT_OPT, "AT+CIPCLOSE", V_NONE},     /* 无连接时可能 ERROR：容忍 */
    {SK_LIT_OPT, "AT+CIPSERVER=0", V_NONE},  /* 未开监听时可能 ERROR：容忍 */
    {SK_LIT, "AT+CIPMUX=0", V_NONE},
    {SK_LIT, "AT+CWMODE_CUR=1", V_NONE},
    {SK_LIT, "AT+CWAUTOCONN=1", V_NONE},
    {SK_RST, "AT+RST", V_NONE},
    {SK_LIT, "AT", V_NONE}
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

/*
 * STA IPv4 严格校验：必须为完整、合法、非零的单播点分十进制地址。
 * 复用 wifi_setup_http_parse_ipv4 的严格解析（拒绝段越界 >255、段数不足/超出、前导零、
 * 尾部残留、回环/多播/保留段）；缺字段（空串）、截断（无闭合引号或段数不足）、
 * 0.0.0.0 等一律不视为有效地址（fail-closed），避免把非法地址当作“已联网”。
 */
static int sta_ip_nonzero(const wifi_setup_t *ws)
{
    uint8_t oct[4];

    if (wifi_setup_http_parse_ipv4(ws->sta_ip, oct) != 0)
    {
        return 0;
    }
    if ((oct[0] | oct[1] | oct[2] | oct[3]) == 0u)
    {
        return 0;   /* 全零兜底 */
    }
    return 1;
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
    /* 解析 STA IP：仅接受带完整闭合引号、长度适配的引号串；缺字段/截断/超长一律置空，
       交由后续 sta_ip_nonzero 的严格 IPv4 校验判定，绝不把半截数据当作有效地址。 */
    {
        static const char tag[] = "+CIFSR:STAIP,\"";
        size_t tag_len = sizeof(tag) - 1u;
        if (strncmp(line, tag, tag_len) == 0)
        {
            const char *q = line + tag_len;
            const char *close_q = strchr(q, '"');
            if (close_q == NULL)
            {
                ws->sta_ip[0] = '\0';   /* 缺闭合引号（行被截断）：不采用 */
            }
            else
            {
                size_t n = (size_t)(close_q - q);
                if (n < sizeof(ws->sta_ip))
                {
                    memcpy(ws->sta_ip, q, n);
                    ws->sta_ip[n] = '\0';
                }
                else
                {
                    ws->sta_ip[0] = '\0';   /* 超长：不采用 */
                }
            }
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
    ws->cleanup_fail = 0u;
    ws->committing = 0u;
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
    ws->committing = 0u;
    ws->cleanup_fail = 0u;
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
    ws->committing = 0u;
    ws->cleanup_fail = 0u;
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
    else if (s->kind == SK_CWSAP_DEF)
    {
        rc = wifi_setup_at_cwsap_ex(&ws->at, 1, ws->ap_ssid, ws->ap_pwd, 6, 3,
                                    now_ms, WS_EXEC_TIMEOUT_MS);
    }
    else
    {
        rc = wifi_setup_at_exec(&ws->at, s->lit, now_ms, to);
    }
    return (rc == WSA_OK) ? 0 : -1;
}

/* ---- 回查严格字段校验（禁止子串误判） ---- */

/* 在 text 中找以 prefix 开头的一行，返回该行指针；无则 NULL。 */
static const char *find_line_prefix(const char *text, const char *prefix)
{
    size_t plen = strlen(prefix);
    const char *p = text;

    while ((p != NULL) && (*p != '\0'))
    {
        const char *e = strchr(p, '\n');
        size_t len = (e != NULL) ? (size_t)(e - p) : strlen(p);
        if ((len >= plen) && (strncmp(p, prefix, plen) == 0))
        {
            return p;
        }
        if (e == NULL)
        {
            break;
        }
        p = e + 1;
    }
    return NULL;
}

/* 要求 line 以 prefix 开头，且其后第一个引号串提取到 out。返回 1 成功。 */
static int quoted_after(const char *line, const char *prefix, char *out, size_t cap)
{
    size_t plen = strlen(prefix);
    const char *p;
    size_t i = 0u;

    if (strncmp(line, prefix, plen) != 0)
    {
        return 0;
    }
    p = line + plen;
    while ((*p != '\0') && (*p != '"')) { p++; }
    if (*p != '"') { return 0; }
    p++;
    while ((*p != '\0') && (*p != '"') && ((i + 1u) < cap))
    {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return (*p == '"') ? 1 : 0;
}

static int verify_cwjap_ssid(wifi_setup_t *ws, const char *prefix)
{
    char ssid[48];
    const char *line = find_line_prefix(ws->query_text, prefix);

    if (line == NULL)
    {
        return 0;
    }
    if (quoted_after(line, prefix, ssid, sizeof(ssid)) == 0)
    {
        return 0;
    }
    return (strcmp(ssid, ws->pending_ssid) == 0) ? 1 : 0;
}

static int verify_cwsap_wpa2(wifi_setup_t *ws)
{
    static const char pfx[] = "+CWSAP_CUR:";
    const char *line = find_line_prefix(ws->query_text, pfx);
    const char *p;
    int ch = 0;
    int ecn = 0;

    if (line == NULL)
    {
        return 0;
    }
    p = line + (sizeof(pfx) - 1u);
    /* 跳过 ssid 引号串 */
    if (*p != '"') { return 0; }
    p++;
    while ((*p != '\0') && (*p != '"')) { p++; }
    if (*p != '"') { return 0; }
    p++;
    if (*p != ',') { return 0; }
    p++;
    /* 跳过 pwd 引号串 */
    if (*p != '"') { return 0; }
    p++;
    while ((*p != '\0') && (*p != '"')) { p++; }
    if (*p != '"') { return 0; }
    p++;
    if (*p != ',') { return 0; }
    p++;
    /* 通道 */
    while ((*p >= '0') && (*p <= '9')) { ch = (ch * 10) + (*p - '0'); p++; }
    if (*p != ',') { return 0; }
    p++;
    /* 加密方式：必须为纯十进制且以合法字段边界收尾（行尾/空白，或逗号分隔的
       AT 固件可选后续字段），拒绝 "3x" 之类带非法后缀的值，同时保留合法可选字段兼容性。 */
    while ((*p >= '0') && (*p <= '9')) { ecn = (ecn * 10) + (*p - '0'); p++; }
    if ((*p != '\0') && (*p != '\r') && (*p != '\n') && (*p != ' ') && (*p != ','))
    {
        return 0;
    }
    if (ecn > 6)
    {
        return 0;   /* 非法加密枚举 */
    }
    return ((ch >= 1) && (ch <= 13) && (ecn == 3)) ? 1 : 0;
}

static int verify_cipap_apip(wifi_setup_t *ws)
{
    static const char pfx[] = "+CIPAP_CUR:";
    const char *line = find_line_prefix(ws->query_text, pfx);
    const char *p;
    char buf[24];
    size_t n = 0u;

    if (line == NULL)
    {
        return 0;
    }
    p = strstr(line, "ip:");
    if (p == NULL) { return 0; }
    p += 3;
    if (*p == '"') { p++; }
    while ((*p != '\0') && (*p != '"') && (*p != ',') && (*p != '\n') && ((n + 1u) < sizeof(buf)))
    {
        buf[n++] = *p++;
    }
    buf[n] = '\0';
    return (strcmp(buf, "192.168.4.1") == 0) ? 1 : 0;
}

static int verify_cwdhcp_ap(wifi_setup_t *ws)
{
    static const char pfx[] = "+CWDHCP_CUR:";
    const char *line = find_line_prefix(ws->query_text, pfx);
    const char *p;
    int v = 0;

    if (line == NULL)
    {
        return 0;
    }
    p = line + (sizeof(pfx) - 1u);
    while (*p == ' ') { p++; }
    if ((*p < '0') || (*p > '9')) { return 0; }
    while ((*p >= '0') && (*p <= '9')) { v = (v * 10) + (*p - '0'); p++; }
    /* 数值必须以合法字段边界收尾（行尾/空白），拒绝 "1x" 之类带非法后缀；
       并校验取值范围（CWDHCP 单值 bitmask 0..3）。 */
    if ((*p != '\0') && (*p != '\r') && (*p != '\n') && (*p != ' '))
    {
        return 0;
    }
    if (v > 3)
    {
        return 0;
    }
    /* CWDHCP 状态位：1=STA 启用、2=AP 启用、3=两者启用。实测 AT1.2.0.0 在
     * AT+CWDHCP_CUR=0,1（STA 启用）后因 AP DHCP 默认启用回显为 3；AP DHCP 开启
     * （供手机取 IP）属期望状态，故 1 或 3 均判通过；越界(>3)与非法后缀已在上方拒绝。 */
    return ((v == 1) || (v == 3)) ? 1 : 0;
}

static int verify_step(wifi_setup_t *ws, ws_verify_t v)
{
    switch (v)
    {
    case V_CWSAP_WPA2:
        return verify_cwsap_wpa2(ws);
    case V_CIPAP_APIP:
        return verify_cipap_apip(ws);
    case V_CWDHCP_AP:
        return verify_cwdhcp_ap(ws);
    case V_CWJAP_CUR_SSID:
        return verify_cwjap_ssid(ws, "+CWJAP_CUR:");
    case V_CWJAP_DEF_SSID:
        return verify_cwjap_ssid(ws, "+CWJAP:");
    default:
        return 1;
    }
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
        s = &steps[ws->step_idx];
        if ((ws->at_ok == 0u) && (step_optional(s) == 0))
        {
            return 2;
        }
        if ((ws->at_ok != 0u) && (verify_step(ws, s->verify) == 0))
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
    size_t hl;

    if ((bl + 1u) >= sizeof(ws->resp_head))
    {
        bl = 0u;
    }
    hl = wifi_setup_http_build_head(ws->resp_head, sizeof(ws->resp_head) - bl, status,
                                    "text/plain; charset=utf-8", bl);
    if (hl == 0u)
    {
        bl = 0u;
    }
    else if (bl > 0u)
    {
        memcpy(&ws->resp_head[hl], body, bl);
    }
    ws->resp_head_len = 0u;   /* 简单响应整段在 resp_head 内 */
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
        int has_cfg = (ws->have_old_config != 0u) ? 1 : 0;
        size_t plen;
        size_t hlen;
        plen = wifi_setup_page_length(ws->token, ws->ap_ssid, has_cfg, ws->last_result);
        if (plen == 0u)
        {
            ws_build_simple(ws, 500, "Internal Error", 0u);
            return;
        }
        hlen = wifi_setup_http_build_head(ws->resp_head, sizeof(ws->resp_head), 200,
                                          "text/html; charset=utf-8", plen);
        if (hlen == 0u)
        {
            ws_build_simple(ws, 500, "Internal Error", 0u);
            return;
        }
        ws->resp_head_len = hlen;   /* 正文按偏移流式渲染，不整页缓存 */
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

/*
 * 响应发送失败：绝不执行 pending_action（不切 STA、不写 DEF、不写 EEPROM）。
 * 关闭当前连接，回到就绪；202 未送达时允许同一 token 在同一窗口内安全重试。
 * 若窗口已过则按超时收尾。
 */
static void abort_response(wifi_setup_t *ws, uint32_t now_ms)
{
    wifi_setup_at_abort(&ws->at);
    wifi_setup_at_reset_parser(&ws->at);
    ws->resp_active = 0u;
    ws->resp_closing = 0u;
    ws->waiting = 0u;
    ws->at_done = 0u;
    ws->at_ok = 0u;
    ws->resp_chunk = 0u;
    ws->pending_action = 0u;
    ws->token_used = 0u;      /* 202 未送达：允许同一 token 重试 */
    ws->busy_client = 0u;
    ws->have_client = 0u;
    wifi_setup_http_reset(&ws->http);
    if ((int32_t)(now_ms - ws->window_deadline_ms) < 0)
    {
        ws->phase = WS_PHASE_READY;
        set_d1(ws, WIFI_SETUP_D1_FAST, now_ms);
    }
    else
    {
        ws->result = WIFI_SETUP_RESULT_TIMEOUT;
        enter_cleanup(ws, now_ms);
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
            abort_response(ws, now_ms);   /* 202 发送失败：不执行提交，回就绪可重试 */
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
        const uint8_t *payload;

        if ((ws->resp_head_len != 0u) && (ws->resp_off >= ws->resp_head_len))
        {
            /* 页面正文：按偏移渲染当前块进 resp_chunk_buf（AT 异步发送期间保持有效） */
            size_t got = wifi_setup_page_render_range(ws->resp_chunk_buf, chunk,
                                                      ws->resp_off - ws->resp_head_len,
                                                      ws->token, ws->ap_ssid,
                                                      (ws->have_old_config != 0u) ? 1 : 0,
                                                      ws->last_result);
            if (got == 0u)
            {
                abort_response(ws, now_ms);
                return;
            }
            chunk = got;
            payload = (const uint8_t *)ws->resp_chunk_buf;
        }
        else
        {
            /* 头部（resp_head 内）或简单响应整段：直接从 resp_head 取 */
            if ((ws->resp_head_len != 0u) && (chunk > (ws->resp_head_len - ws->resp_off)))
            {
                chunk = ws->resp_head_len - ws->resp_off;
            }
            payload = (const uint8_t *)&ws->resp_head[ws->resp_off];
        }
        ws->resp_chunk = chunk;
        if (wifi_setup_at_send(&ws->at, ws->resp_link, payload, chunk,
                               now_ms, WS_SEND_TIMEOUT_MS) != WSA_OK)
        {
            abort_response(ws, now_ms);   /* 首块发送失败：不执行提交，回就绪可重试 */
            return;
        }
        ws->waiting = 1u;
    }
}

/*
 * 收尾驱动：逐条尽力而为（单条失败不中止），最后 AT+RST 复位并 AT 复核。
 * 任一命令未确认（ERROR/超时/IO 失败）即置 cleanup_fail，供上层不谎报“正常完成”。
 * 返回 1=收尾序列结束。
 */
static int drive_cleanup(wifi_setup_t *ws, uint32_t now_ms)
{
    const ws_step_t *steps = s_cleanup;
    int count = (int)(sizeof(s_cleanup) / sizeof(s_cleanup[0]));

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
            if (step_optional(&steps[ws->step_idx]) == 0)
            {
                ws->cleanup_fail = 1u;
            }
        }
        else if (steps[ws->step_idx].kind == SK_RST)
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
        ws->cleanup_fail = 1u;
        ws->step_idx++;
        return (ws->step_idx >= count) ? 1 : 0;
    }
    ws->waiting = 1u;
    return 0;
}

/* ===== 试连 / 固化 / 收尾 ===== */
/* 把 4 字节 IPv4 格式化为点分十进制写入 out_gateway_host。 */
static void format_ipv4_host(wifi_setup_t *ws, const uint8_t ip[4])
{
    size_t pos = 0u;
    uint8_t i;

    for (i = 0u; i < 4u; i++)
    {
        uint8_t v = ip[i];
        char tmp[3];
        size_t n = 0u;
        size_t k;
        if (v == 0u) { tmp[n++] = '0'; }
        else
        {
            char rev[3];
            size_t r = 0u;
            while (v > 0u) { rev[r++] = (char)('0' + (v % 10u)); v = (uint8_t)(v / 10u); }
            while (r > 0u) { tmp[n++] = rev[--r]; }
        }
        for (k = 0u; k < n; k++)
        {
            if ((pos + 1u) < sizeof(ws->out_gateway_host)) { ws->out_gateway_host[pos++] = tmp[k]; }
        }
        if ((i < 3u) && ((pos + 1u) < sizeof(ws->out_gateway_host)))
        {
            ws->out_gateway_host[pos++] = '.';
        }
    }
    ws->out_gateway_host[pos] = '\0';
}

static void publish_gateway(wifi_setup_t *ws, const uint8_t ip[4], uint16_t port)
{
    format_ipv4_host(ws, ip);
    ws->out_gateway_port = port;
    ws->out_network_configured = 1u;
    ws->out_have_gateway = 1u;
}

/* 仅发布库里仍有效的记录；无有效记录则标记无可用网关（未确认分区不得发布未保存的新网关）。 */
static void publish_from_store(wifi_setup_t *ws)
{
    wifi_setup_cfg_rec_t rec;

    if (wifi_setup_store_load(&ws->store, &rec) == WIFI_SETUP_STORE_OK)
    {
        publish_gateway(ws, rec.ipv4, rec.port);
    }
    else
    {
        ws->out_have_gateway = 0u;
        ws->out_gateway_host[0] = '\0';
        ws->out_gateway_port = 0u;
        ws->out_network_configured = 0u;
    }
}

/*
 * bypass_window!=0：已进入固化点(DEF 已开始/完成)，须“有界收尾”，不再因窗口中途到期而放弃网关写入。
 * bypass_window==0：本次为固化前（keep 试连完成后）的保存，仍须复查窗口，过期则丢弃。
 */
static void do_save_and_finish(wifi_setup_t *ws, uint32_t now_ms, int bypass_window)
{
    uint32_t seq = 0u;
    int rc;

    if ((bypass_window == 0) && ((int32_t)(now_ms - ws->window_deadline_ms) >= 0))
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
        publish_gateway(ws, ws->pending_ip, ws->pending_port);   /* 仅已保存有效记录才发布 */
    }
    else
    {
        /* ESP 已写入而网关未保存：单独报告，保留旧有效槽；只发布库内仍有效的旧记录。 */
        ws->result = WIFI_SETUP_RESULT_EEPROM_FAILED;
        publish_from_store(ws);
    }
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
    /*
     * 重新武装 KEY3 检测器（严格“按下锁存直至稳定释放”）：
     * 仅当最后一次采样显示按键已松开（last_raw==0）时才重置检测器；若仍按住（last_raw!=0）
     * 则保留“已触发”锁存状态，避免同一次长按在本次退出后立即再次触发、导致反复重入配网。
     * 物理松开后（stable_pressed 回到 0）再按下，wifi_setup_key_update 才会清零 triggered 重新计时。
     */
    if (ws->key.last_raw == 0u)
    {
        wifi_setup_key_init(&ws->key, WIFI_SETUP_HOLD_MS, WIFI_SETUP_KEY_DEBOUNCE_MS);
    }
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
    if ((ws->phase == WS_PHASE_IDLE) || (ws->phase == WS_PHASE_DONE))
    {
        (void)start_provisioning(ws, now_ms);   /* DONE 也可再次长按重入配网 */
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

    /* 窗口到期（AP 建链/就绪/试连阶段；固化点已开始则豁免，保证有界收尾） */
    if (((ws->phase == WS_PHASE_AP_BUILD) || (ws->phase == WS_PHASE_READY) ||
         (ws->phase == WS_PHASE_SENDING) || (ws->phase == WS_PHASE_TRIAL) ||
         ((ws->phase == WS_PHASE_COMMIT) && (ws->committing == 0u))) &&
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
                /* 重试前先释放已开资源：中止当前 AT 事务并从头重放建链序列
                   （s_ap_steps 首段即 AT+CIPMUX=0 / AT+CIPSERVER=0 / AT+CIPCLOSE，
                    关闭已开的监听与连接，再重新建 AP）。 */
                wifi_setup_at_abort(&ws->at);
                wifi_setup_at_reset_parser(&ws->at);
                reset_steps(ws);
                set_d1(ws, WIFI_SETUP_D1_SLOW, now_ms);
            }
            else
            {
                /* 重试仍失败：置明确失败结果并进入故障退出；故障闪灯后由 WS_PHASE_FAULT
                   处理统一走有界清理（切回 STA、复位），不再停留在半开热点。 */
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
                    do_save_and_finish(ws, now_ms, 0);   /* keep：固化前复查窗口，仅写网关 */
                }
                else if ((int32_t)(now_ms - ws->window_deadline_ms) >= 0)
                {
                    ws->result = WIFI_SETUP_RESULT_TIMEOUT;   /* 固化前窗口已过：丢弃，不写 DEF/EEPROM */
                    enter_cleanup(ws, now_ms);
                }
                else
                {
                    reset_steps(ws);
                    ws->phase = WS_PHASE_COMMIT;
                    ws->committing = 1u;   /* 之后窗口中途到期也有界收尾 */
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
            do_save_and_finish(ws, now_ms, 1);   /* 已固化：有界收尾，按已保存结果收尾 */
        }
        else if (r == 2)
        {
            handle_trial_fail(ws, now_ms);
        }
        break;

    case WS_PHASE_FAULT:
        if (wifi_setup_d1_fault_done((uint32_t)(now_ms - ws->d1_t0)) != 0)
        {
            /*
             * 故障闪灯结束后统一走有界收尾（与正常退出同一清理路径）：关闭监听/连接、
             * 切回 STA 模式并复位，确认模块响应后再交还网络组，避免“只闪灯不清理”
             * 留下半开的热点/连接。收尾完成后按已置的失败结果上报（如 AP_FAILED）。
             */
            enter_cleanup(ws, now_ms);
        }
        break;

    case WS_PHASE_CLEANUP:
        r = drive_cleanup(ws, now_ms);
        if (r == 1)
        {
            if (ws->cleanup_fail != 0u)
            {
                ws->result = WIFI_SETUP_RESULT_CLEANUP_FAILED;   /* 收尾/复位未确认：不得报为完成 */
            }
            ws_finish(ws, now_ms);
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
