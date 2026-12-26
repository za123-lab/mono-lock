/*
 * wifi_setup_http.c —— 手机配网页轻量 HTTP 解析 / 表单校验 / 响应头生成实现。
 * 说明见 wifi_setup_http.h。纯 C，无 HAL/RTOS/动态分配，使用块注释与块首声明（ARMCC5 兼容）。
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "wifi_setup_http.h"
#include "lock_deadline.h"

typedef struct
{
    const char *host;
    size_t      host_len;
    const char *origin;
    size_t      origin_len;
    const char *ctype;
    size_t      ctype_len;
    const char *clen;
    size_t      clen_len;
    int         has_host;
    int         has_origin;
    int         has_ctype;
    int         has_clen;
    int         has_te;
    int         dup;
} wshp_head_info_t;

static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len > 0u)
    {
        *p++ = 0u;
        len--;
    }
}

static size_t append_str(char *dst, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        if ((pos + 1u) >= cap)
        {
            return 0u;
        }
        dst[pos++] = *s++;
    }
    dst[pos] = '\0';
    return pos;
}

static size_t append_size(char *dst, size_t cap, size_t pos, size_t v)
{
    char tmp[24];
    size_t n = 0u;

    if (v == 0u)
    {
        tmp[n++] = '0';
    }
    else
    {
        while (v > 0u)
        {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u)
    {
        if ((pos + 1u) >= cap)
        {
            return 0u;
        }
        dst[pos++] = tmp[--n];
    }
    dst[pos] = '\0';
    return pos;
}

static int ci_equal(const char *a, size_t alen, const char *b)
{
    size_t i;
    if (alen != strlen(b))
    {
        return 0;
    }
    for (i = 0u; i < alen; i++)
    {
        char ca = a[i];
        char cb = b[i];
        if ((ca >= 'A') && (ca <= 'Z')) { ca = (char)(ca - 'A' + 'a'); }
        if ((cb >= 'A') && (cb <= 'Z')) { cb = (char)(cb - 'A' + 'a'); }
        if (ca != cb) { return 0; }
    }
    return 1;
}

/* a[0..alen) 是否以 prefix 为前缀（大小写不敏感）。 */
static int ci_prefix(const char *a, size_t alen, const char *prefix)
{
    size_t n = strlen(prefix);
    size_t i;
    if (alen < n)
    {
        return 0;
    }
    for (i = 0u; i < n; i++)
    {
        char ca = a[i];
        char cb = prefix[i];
        if ((ca >= 'A') && (ca <= 'Z')) { ca = (char)(ca - 'A' + 'a'); }
        if ((cb >= 'A') && (cb <= 'Z')) { cb = (char)(cb - 'A' + 'a'); }
        if (ca != cb) { return 0; }
    }
    return 1;
}

/* 在 [s,end) 中查找 CRLF，返回指向 '\r' 的指针，找不到返回 NULL。 */
static char *find_crlf(char *s, char *end)
{
    char *p = s;
    while ((p + 1) < end)
    {
        if ((p[0] == '\r') && (p[1] == '\n'))
        {
            return p;
        }
        p++;
    }
    return NULL;
}

/* 扫描头部各关键字段（指针指向 head 内部，不复制）。 */
static void scan_head(char *head, size_t head_len, wshp_head_info_t *hi)
{
    char *end = head + head_len;
    char *p;
    char *eol;

    memset(hi, 0, sizeof(*hi));
    eol = find_crlf(head, end);   /* 跳过请求行 */
    if (eol == NULL)
    {
        return;
    }
    p = eol + 2;
    while (p < end)
    {
        char *line_end;
        char *colon;
        const char *name;
        size_t name_len;
        const char *val;
        size_t val_len;

        if (((p + 1) < end) && (p[0] == '\r') && (p[1] == '\n'))
        {
            break;   /* 头部结束 */
        }
        line_end = find_crlf(p, end);
        if (line_end == NULL)
        {
            break;
        }
        colon = (char *)memchr(p, ':', (size_t)(line_end - p));
        if (colon != NULL)
        {
            name = p;
            name_len = (size_t)(colon - p);
            val = colon + 1;
            val_len = (size_t)(line_end - (colon + 1));
            while ((val_len > 0u) && ((*val == ' ') || (*val == '\t')))
            {
                val++;
                val_len--;
            }
            if (ci_equal(name, name_len, "host"))
            {
                if (hi->has_host) { hi->dup = 1; }
                hi->host = val; hi->host_len = val_len; hi->has_host = 1;
            }
            else if (ci_equal(name, name_len, "origin"))
            {
                if (hi->has_origin) { hi->dup = 1; }
                hi->origin = val; hi->origin_len = val_len; hi->has_origin = 1;
            }
            else if (ci_equal(name, name_len, "content-type"))
            {
                if (hi->has_ctype) { hi->dup = 1; }
                hi->ctype = val; hi->ctype_len = val_len; hi->has_ctype = 1;
            }
            else if (ci_equal(name, name_len, "content-length"))
            {
                if (hi->has_clen) { hi->dup = 1; }
                hi->clen = val; hi->clen_len = val_len; hi->has_clen = 1;
            }
            else if (ci_equal(name, name_len, "transfer-encoding"))
            {
                hi->has_te = 1;
            }
        }
        p = line_end + 2;
    }
}

void wifi_setup_http_init(wifi_setup_http_t *http, const wifi_setup_http_cb_t *cb, void *user)
{
    if (http == NULL)
    {
        return;
    }
    memset(http, 0, sizeof(*http));
    http->parser.state = WSHP_STATE_HEAD;
    if (cb != NULL)
    {
        http->cb = *cb;
    }
    else
    {
        http->cb.user = user;
    }
}

void wifi_setup_http_reset(wifi_setup_http_t *http)
{
    if (http == NULL)
    {
        return;
    }
    secure_zero(http->parser.head, sizeof(http->parser.head));
    secure_zero(http->parser.body, sizeof(http->parser.body));
    http->parser.head_len = 0u;
    http->parser.body_len = 0u;
    http->parser.content_length = 0u;
    http->parser.has_content_length = 0u;
    http->parser.state = WSHP_STATE_HEAD;
    http->parser.status = 0;
    http->parser.start_ms = 0u;
    http->parser.started = 0u;
}

static int parse_clen_value(const char *s, size_t len, size_t *out)
{
    size_t i;
    size_t v = 0u;

    if ((len == 0u) || (len > 6u))
    {
        return -1;
    }
    for (i = 0u; i < len; i++)
    {
        if ((s[i] < '0') || (s[i] > '9'))
        {
            return -1;
        }
        v = (v * 10u) + (size_t)(s[i] - '0');
    }
    *out = v;
    return 0;
}

int wifi_setup_http_feed(wifi_setup_http_t *http, const uint8_t *data, size_t len, uint32_t now_ms)
{
    wifi_setup_http_parser_t *p;
    size_t idx = 0u;

    if ((http == NULL) || (data == NULL) || (len == 0u))
    {
        return 0;
    }
    p = &http->parser;
    if (p->state == WSHP_STATE_DONE)
    {
        return 1;
    }
    if (p->state == WSHP_STATE_ERROR)
    {
        return -1;
    }
    if (p->started == 0u)
    {
        p->started = 1u;
        p->start_ms = now_ms;
    }
    if (lock_deadline_expired(now_ms, p->start_ms + WSHP_TIMEOUT_MS) != 0)
    {
        p->state = WSHP_STATE_ERROR;
        p->status = 400;
        if (http->cb.on_error != NULL) { http->cb.on_error(http->cb.user, 400); }
        return -1;
    }

    while (idx < len)
    {
        if (p->state == WSHP_STATE_HEAD)
        {
            if (p->head_len >= WSHP_HEAD_MAX)
            {
                p->state = WSHP_STATE_ERROR;
                p->status = 413;
                if (http->cb.on_error != NULL) { http->cb.on_error(http->cb.user, 413); }
                return -1;
            }
            p->head[p->head_len++] = (char)data[idx++];
            p->head[p->head_len] = '\0';
            if ((p->head_len >= 4u) &&
                (memcmp(&p->head[p->head_len - 4u], "\r\n\r\n", 4u) == 0))
            {
                wshp_head_info_t hi;
                size_t cl = 0u;
                scan_head(p->head, p->head_len, &hi);
                if ((hi.has_te != 0) || (hi.dup != 0))
                {
                    p->state = WSHP_STATE_ERROR;
                    p->status = 400;
                    if (http->cb.on_error != NULL) { http->cb.on_error(http->cb.user, 400); }
                    return -1;
                }
                if (hi.has_clen != 0)
                {
                    if (parse_clen_value(hi.clen, hi.clen_len, &cl) != 0)
                    {
                        p->state = WSHP_STATE_ERROR;
                        p->status = 400;
                        if (http->cb.on_error != NULL) { http->cb.on_error(http->cb.user, 400); }
                        return -1;
                    }
                    if (cl > WSHP_BODY_MAX)
                    {
                        p->state = WSHP_STATE_ERROR;
                        p->status = 413;
                        if (http->cb.on_error != NULL) { http->cb.on_error(http->cb.user, 413); }
                        return -1;
                    }
                    p->content_length = cl;
                    p->has_content_length = 1u;
                }
                else
                {
                    p->content_length = 0u;
                    p->has_content_length = 0u;
                }
                if (p->content_length == 0u)
                {
                    p->state = WSHP_STATE_DONE;
                    break;
                }
                p->state = WSHP_STATE_BODY;
            }
        }
        else if (p->state == WSHP_STATE_BODY)
        {
            size_t need = p->content_length - p->body_len;
            size_t avail = len - idx;
            size_t take = (avail < need) ? avail : need;

            if ((p->body_len + take) > WSHP_BODY_MAX)
            {
                p->state = WSHP_STATE_ERROR;
                p->status = 413;
                if (http->cb.on_error != NULL) { http->cb.on_error(http->cb.user, 413); }
                return -1;
            }
            memcpy(&p->body[p->body_len], &data[idx], take);
            p->body_len += take;
            idx += take;
            if (p->body_len == p->content_length)
            {
                p->state = WSHP_STATE_DONE;
                break;
            }
        }
        else
        {
            break;
        }
    }
    return (p->state == WSHP_STATE_DONE) ? 1 : 0;
}

/* URL 表单解码一（'+'→空格，%XX→字节）；失败返回 -1；解码后不得含 NUL/CR/LF/控制符。 */
static int form_decode(const char *src, size_t src_len, char *dst, size_t dst_cap)
{
    size_t i = 0u;
    size_t o = 0u;

    while (i < src_len)
    {
        char c = src[i++];
        unsigned char out;
        if (c == '+')
        {
            out = (unsigned char)' ';
        }
        else if (c == '%')
        {
            int hi;
            int lo;
            if ((i + 2u) > src_len)
            {
                return -1;
            }
            hi = src[i];
            lo = src[i + 1u];
            if ((hi >= '0') && (hi <= '9')) { hi = hi - '0'; }
            else if ((hi >= 'a') && (hi <= 'f')) { hi = hi - 'a' + 10; }
            else if ((hi >= 'A') && (hi <= 'F')) { hi = hi - 'A' + 10; }
            else { return -1; }
            if ((lo >= '0') && (lo <= '9')) { lo = lo - '0'; }
            else if ((lo >= 'a') && (lo <= 'f')) { lo = lo - 'a' + 10; }
            else if ((lo >= 'A') && (lo <= 'F')) { lo = lo - 'A' + 10; }
            else { return -1; }
            out = (unsigned char)((hi << 4) | lo);
            i += 2u;
        }
        else
        {
            out = (unsigned char)c;
        }
        if ((out < 0x20u) || (out == 0x7Fu))
        {
            return -1;
        }
        if ((o + 1u) >= dst_cap)
        {
            return -1;
        }
        dst[o++] = (char)out;
    }
    dst[o] = '\0';
    return 0;
}

int wifi_setup_http_parse_ipv4(const char *s, uint8_t out[4])
{
    int part = 0;
    const char *p = s;

    if ((s == NULL) || (out == NULL))
    {
        return -1;
    }
    while (part < 4)
    {
        int val = 0;
        int digits = 0;
        const char *start = p;
        while ((*p >= '0') && (*p <= '9'))
        {
            val = (val * 10) + (*p - '0');
            digits++;
            p++;
            if (digits > 3) { return -1; }
        }
        if (digits == 0) { return -1; }
        if ((digits > 1) && (start[0] == '0')) { return -1; }  /* 拒绝前导零 */
        if (val > 255) { return -1; }
        out[part] = (uint8_t)val;
        part++;
        if (part < 4)
        {
            if (*p != '.') { return -1; }
            p++;
        }
    }
    if (*p != '\0') { return -1; }
    /* 单播限制 */
    if ((out[0] == 0u) || (out[0] == 127u) || (out[0] >= 224u))
    {
        return -1;
    }
    if ((out[0] == 255u) && (out[1] == 255u) && (out[2] == 255u) && (out[3] == 255u))
    {
        return -1;
    }
    return 0;
}

int wifi_setup_http_parse_port(const char *s, uint16_t *out)
{
    size_t n;
    size_t i;
    unsigned long v = 0u;

    if ((s == NULL) || (out == NULL))
    {
        return -1;
    }
    n = strlen(s);
    if ((n == 0u) || (n > 5u))
    {
        return -1;
    }
    if (s[0] == '0')
    {
        return -1;   /* 拒绝前导零（含 "0" 本身，端口从 1 起） */
    }
    for (i = 0u; i < n; i++)
    {
        if ((s[i] < '0') || (s[i] > '9')) { return -1; }
        v = (v * 10ul) + (unsigned long)(s[i] - '0');
    }
    if ((v < 1ul) || (v > 65535ul))
    {
        return -1;
    }
    *out = (uint16_t)v;
    return 0;
}

static int utf8_valid_len(const unsigned char *s, size_t n, size_t *ok_len)
{
    size_t i = 0u;

    while (i < n)
    {
        unsigned char c = s[i];
        if (c < 0x80u)
        {
            if ((c < 0x20u) || (c == 0x7Fu)) { return -1; }
            i++;
        }
        else if ((c & 0xE0u) == 0xC0u)
        {
            if ((i + 1u) >= n) { return -1; }
            if ((s[i + 1u] & 0xC0u) != 0x80u) { return -1; }
            if (c < 0xC2u) { return -1; }   /* 过短编码/overlong */
            i += 2u;
        }
        else if ((c & 0xF0u) == 0xE0u)
        {
            unsigned int cp;
            if ((i + 2u) >= n) { return -1; }
            if (((s[i + 1u] & 0xC0u) != 0x80u) || ((s[i + 2u] & 0xC0u) != 0x80u)) { return -1; }
            cp = ((unsigned int)(c & 0x0Fu) << 12) | ((unsigned int)(s[i + 1u] & 0x3Fu) << 6) |
                 (unsigned int)(s[i + 2u] & 0x3Fu);
            if (cp < 0x800u) { return -1; }
            if ((cp >= 0xD800u) && (cp <= 0xDFFFu)) { return -1; }  /* 代理项 */
            i += 3u;
        }
        else if ((c & 0xF8u) == 0xF0u)
        {
            unsigned int cp;
            if ((i + 3u) >= n) { return -1; }
            if (((s[i + 1u] & 0xC0u) != 0x80u) || ((s[i + 2u] & 0xC0u) != 0x80u) ||
                ((s[i + 3u] & 0xC0u) != 0x80u)) { return -1; }
            cp = ((unsigned int)(c & 0x07u) << 18) | ((unsigned int)(s[i + 1u] & 0x3Fu) << 12) |
                 ((unsigned int)(s[i + 2u] & 0x3Fu) << 6) | (unsigned int)(s[i + 3u] & 0x3Fu);
            if ((cp < 0x10000u) || (cp > 0x10FFFFu)) { return -1; }
            i += 4u;
        }
        else
        {
            return -1;
        }
    }
    if (ok_len != NULL) { *ok_len = i; }
    return 0;
}

int wifi_setup_http_validate_ssid(const char *s)
{
    size_t n;

    if (s == NULL)
    {
        return -1;
    }
    n = strlen(s);
    if ((n < 1u) || (n > 32u))
    {
        return -1;
    }
    return utf8_valid_len((const unsigned char *)s, n, NULL);
}

int wifi_setup_http_validate_password(const char *s)
{
    size_t n;
    size_t i;

    if (s == NULL)
    {
        return -1;
    }
    n = strlen(s);
    if ((n < 8u) || (n > 63u))
    {
        return -1;
    }
    for (i = 0u; i < n; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if ((c < 0x20u) || (c > 0x7Eu))
        {
            return -1;
        }
    }
    return 0;
}

/* 表单字段分发到 req；返回 0 成功，非 0 = 400。 */
static int store_field(wshp_request_t *req, const char *name, const char *value, int is_cancel)
{
    if (strcmp(name, "token") == 0)
    {
        if (req->has_token) { return 400; }
        if (strlen(value) == 0u) { return 400; }
        if (strlen(value) >= sizeof(req->token)) { return 400; }
        strcpy(req->token, value);
        req->has_token = 1u;
        return 0;
    }
    if (is_cancel != 0)
    {
        return 400;   /* /cancel 只接受 token */
    }
    if (strcmp(name, "mode") == 0)
    {
        if (req->has_mode) { return 400; }
        if (strlen(value) >= sizeof(req->mode)) { return 400; }
        strcpy(req->mode, value);
        req->has_mode = 1u;
        return 0;
    }
    if (strcmp(name, "host") == 0)
    {
        if (req->has_gw_host) { return 400; }
        if (strlen(value) >= sizeof(req->gw_host)) { return 400; }
        strcpy(req->gw_host, value);
        req->has_gw_host = 1u;
        return 0;
    }
    if (strcmp(name, "port") == 0)
    {
        if (req->has_port) { return 400; }
        if (strlen(value) >= sizeof(req->port_str)) { return 400; }
        strcpy(req->port_str, value);
        req->has_port = 1u;
        return 0;
    }
    if (strcmp(name, "ssid") == 0)
    {
        if (req->has_ssid) { return 400; }
        if (strlen(value) >= sizeof(req->ssid)) { return 400; }
        strcpy(req->ssid, value);
        req->has_ssid = 1u;
        return 0;
    }
    if (strcmp(name, "password") == 0)
    {
        if (req->has_password) { return 400; }
        if (strlen(value) >= sizeof(req->password)) { return 400; }
        strcpy(req->password, value);
        req->has_password = 1u;
        return 0;
    }
    return 400;   /* 未知字段 */
}

static int host_ok(const char *s, size_t len)
{
    /* 仅 "192.168.4.1" 或 "192.168.4.1:80" */
    if ((len == 11u) && (memcmp(s, "192.168.4.1", 11u) == 0)) { return 1; }
    if ((len == 14u) && (memcmp(s, "192.168.4.1:80", 14u) == 0)) { return 1; }
    return 0;
}

static int origin_ok(const char *s, size_t len)
{
    if ((len == 18u) && (memcmp(s, "http://192.168.4.1", 18u) == 0)) { return 1; }
    if ((len == 21u) && (memcmp(s, "http://192.168.4.1:80", 21u) == 0)) { return 1; }
    return 0;
}

int wifi_setup_http_parse(wifi_setup_http_t *http, wshp_request_t *out)
{
    wifi_setup_http_parser_t *p;
    wshp_head_info_t hi;
    char *head;
    char *end;
    char *eol;
    char *sp1;
    char *sp2;
    const char *method_s;
    size_t method_len;
    int status = 0;

    if ((http == NULL) || (out == NULL))
    {
        return 400;
    }
    p = &http->parser;
    if (p->state != WSHP_STATE_DONE)
    {
        return 400;
    }
    memset(out, 0, sizeof(*out));
    head = p->head;
    end = head + p->head_len;
    eol = find_crlf(head, end);
    if (eol == NULL)
    {
        return 400;
    }
    sp1 = (char *)memchr(head, ' ', (size_t)(eol - head));
    if (sp1 == NULL)
    {
        return 400;
    }
    sp2 = (char *)memchr(sp1 + 1, ' ', (size_t)(eol - (sp1 + 1)));
    if (sp2 == NULL)
    {
        return 400;
    }
    method_s = head;
    method_len = (size_t)(sp1 - head);
    if ((method_len == 3u) && (memcmp(method_s, "GET", 3u) == 0))
    {
        out->method = WSHP_METHOD_GET;
    }
    else if ((method_len == 4u) && (memcmp(method_s, "POST", 4u) == 0))
    {
        out->method = WSHP_METHOD_POST;
    }
    else
    {
        return 400;
    }
    /* 路径 */
    {
        size_t path_len = (size_t)(sp2 - (sp1 + 1));
        if ((path_len == 0u) || (path_len >= sizeof(out->path)))
        {
            return 400;
        }
        memcpy(out->path, sp1 + 1, path_len);
        out->path[path_len] = '\0';
    }

    scan_head(head, p->head_len, &hi);
    if ((hi.has_te != 0) || (hi.dup != 0))
    {
        return 400;
    }
    /* Host 必填且仅 192.168.4.1(:80) */
    if ((hi.has_host == 0) || (host_ok(hi.host, hi.host_len) == 0))
    {
        return 400;
    }
    memcpy(out->host_header, hi.host, hi.host_len < sizeof(out->host_header) - 1u ?
           hi.host_len : sizeof(out->host_header) - 1u);
    /* Origin 可选，但若存在仅接受本页来源 */
    if (hi.has_origin != 0)
    {
        if (origin_ok(hi.origin, hi.origin_len) == 0)
        {
            return 400;
        }
        out->have_origin = 1u;
    }

    if (out->method == WSHP_METHOD_GET)
    {
        if (strcmp(out->path, "/") != 0)
        {
            return 400;
        }
        return 0;
    }

    /* POST */
    if ((strcmp(out->path, "/configure") != 0) && (strcmp(out->path, "/cancel") != 0))
    {
        return 400;
    }
    /* Content-Type 必须为 application/x-www-form-urlencoded（允许 "; charset=..." 后缀） */
    if ((hi.has_ctype == 0) ||
        (ci_prefix(hi.ctype, hi.ctype_len, "application/x-www-form-urlencoded") == 0))
    {
        return 400;
    }
    /* Content-Length 必须存在且等于实际正文长度 */
    if ((hi.has_clen == 0) || (p->has_content_length == 0u) ||
        (p->content_length != p->body_len))
    {
        return 400;
    }

    /* 解析表单 */
    {
        int is_cancel = (strcmp(out->path, "/cancel") == 0) ? 1 : 0;
        size_t i = 0u;
        char name[24];
        char value[WSHP_VALUE_MAX];

        p->body[p->body_len] = '\0';
        while (i < p->body_len)
        {
            size_t j = i;
            const char *pair;
            size_t pair_len;
            const char *eqp;
            size_t nlen;
            size_t vlen;
            while ((j < p->body_len) && (p->body[j] != '&'))
            {
                j++;
            }
            /* pair = [i, j) */
            if (j == i)
            {
                status = 400;
                break;
            }
            pair_len = j - i;
            pair = &p->body[i];
            eqp = (const char *)memchr(pair, '=', pair_len);
            if (eqp == NULL)
            {
                status = 400;
                break;
            }
            nlen = (size_t)(eqp - pair);
            vlen = pair_len - nlen - 1u;
            if (form_decode(pair, nlen, name, sizeof(name)) != 0)
            {
                status = 400;
                break;
            }
            if (form_decode(eqp + 1, vlen, value, sizeof(value)) != 0)
            {
                status = 400;
                break;
            }
            status = store_field(out, name, value, is_cancel);
            if (status != 0)
            {
                break;
            }
            i = j + 1u;
        }
        secure_zero(name, sizeof(name));
        secure_zero(value, sizeof(value));
    }
    if (status != 0)
    {
        return status;
    }

    if (out->has_token == 0)
    {
        return 400;
    }
    if (strcmp(out->path, "/cancel") == 0)
    {
        return 0;   /* /cancel 仅需 token（已校验） */
    }
    /* /configure 必填 token/mode/host/port */
    if ((out->has_mode == 0) || (out->has_gw_host == 0) || (out->has_port == 0))
    {
        return 400;
    }
    {
        uint8_t ipbytes[4];
        uint16_t portnum;
        if (wifi_setup_http_parse_ipv4(out->gw_host, ipbytes) != 0)
        {
            return 400;
        }
        if (wifi_setup_http_parse_port(out->port_str, &portnum) != 0)
        {
            return 400;
        }
    }
    if (strcmp(out->mode, "replace") == 0)
    {
        if ((out->has_ssid == 0) || (out->has_password == 0))
        {
            return 400;
        }
        if (wifi_setup_http_validate_ssid(out->ssid) != 0)
        {
            return 400;
        }
        if (wifi_setup_http_validate_password(out->password) != 0)
        {
            return 400;
        }
    }
    else if (strcmp(out->mode, "keep") == 0)
    {
        if ((out->has_ssid != 0) || (out->has_password != 0))
        {
            return 400;   /* keep 拒收 ssid/password */
        }
    }
    else
    {
        return 400;
    }
    return 0;
}

const char *wifi_setup_http_reason(int status)
{
    switch (status)
    {
    case 200: return "OK";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    default:  return "Error";
    }
}

size_t wifi_setup_http_build_head(char *dst, size_t cap, int status,
                                  const char *content_type, size_t content_length)
{
    size_t pos = 0u;
    const char *ct = (content_type != NULL) ? content_type : "text/plain; charset=utf-8";

    pos = append_str(dst, cap, pos, "HTTP/1.1 ");
    if (pos != 0u) { pos = append_size(dst, cap, pos, (size_t)status); }
    if (pos != 0u) { pos = append_str(dst, cap, pos, " "); }
    if (pos != 0u) { pos = append_str(dst, cap, pos, wifi_setup_http_reason(status)); }
    if (pos != 0u) { pos = append_str(dst, cap, pos, "\r\nContent-Type: "); }
    if (pos != 0u) { pos = append_str(dst, cap, pos, ct); }
    if (pos != 0u) { pos = append_str(dst, cap, pos, "\r\nContent-Length: "); }
    if (pos != 0u) { pos = append_size(dst, cap, pos, content_length); }
    if (pos != 0u) { pos = append_str(dst, cap, pos, "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"); }
    if (pos == 0u)
    {
        dst[0] = '\0';
    }
    return pos;
}
