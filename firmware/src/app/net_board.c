#if defined(LOCK_INTEG) || defined(NET_HOST_TEST)
/*
 * net_board —— 板端 v6 协议会话引擎（纯 C，无 HAL/RTOS/mbedtls 依赖）。
 *
 * 实现范围：HELLO / PING / TIME / SYNC / STAT / AUTH / SETPW / CARDDEL /
 *           CARDADD(WAIT+终态事件) / FPADD(WAIT+终态事件) / FPDEL(等真实终态后回包) /
 *           UNLOCK（转 ops.remote_unlock）/ PWINFO / CARDS / FPCNT / CARDLIST / FPLIST /
 *           MODE PEEK（查询/设置，op8/op9）/ TEMPPW ADD·LIST·详情·DEL·CLR（op10..14）。
 * 其余协议指令（SETAPW/USER/CARDBIND/FPBIND/CARDCLR/FPCLR/CARD）
 * 不在本轮板端链路范围：已登录时明确回 error 15（UNSUPPORTED），不伪造成功。
 */
#include <string.h>
#include "net_board.h"

#define FRAME_REQUEST 1u
#define FRAME_REPLY   2u
#define FRAME_ERROR   3u
#define FRAME_EVENT   4u

#define VAL_STR   1u
#define VAL_UINT  2u
#define VAL_BOOL  3u
#define VAL_NULL  4u

#define MAX_SAFE_INT 9007199254740991ULL
#define MAX_EVENT_TS 8640000000000000ULL
#define MAX_PAYLOAD_FIELDS 4u
#define MAX_KEY_LEN 14u

typedef struct
{
    uint8_t  kind;
    uint64_t id;
    char     op[12];
    uint64_t ts;
    uint8_t  has_ts;
    uint8_t  nfields;
    struct
    {
        char     key[MAX_KEY_LEN + 1u];
        uint8_t  type;
        uint64_t num;
    } f[MAX_PAYLOAD_FIELDS];
    char     str[288];     /* 第 1 个字符串字段值（长字符串：HELLO/AUTH/SETPW/uid 等） */
    uint16_t str_len;
    uint8_t  str_present;
    char     str2[100];    /* 第 2 个字符串字段值（TEMPPW pin/ref、USER 的 name：≤96 B + NUL） */
    uint16_t str2_len;
    int8_t   str_idx1;     /* 承载 str 的字段下标；-1=无 */
    int8_t   str_idx2;     /* 承载 str2 的字段下标；-1=无 */
    uint16_t payload_off; /* 在 line_buf 中的原始 payload 切片 */
    uint16_t payload_len;
} frame_t;

typedef struct
{
    char  *buf;
    size_t cap;
    size_t len;
    uint8_t err;
} sb_t;

/* ---- 字符串缓冲（避免 stdio / snprintf） ---- */

static void sb_init(sb_t *sb, char *buf, size_t cap)
{
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0u;
    sb->err = 0u;
    if (cap > 0u)
    {
        buf[0] = '\0';
    }
}

static void sb_ch(sb_t *sb, char c)
{
    if ((sb->err != 0u) || ((sb->len + 1u) >= sb->cap))
    {
        sb->err = 1u;
        return;
    }
    sb->buf[sb->len++] = c;
    sb->buf[sb->len] = '\0';
}

static void sb_str(sb_t *sb, const char *s)
{
    while ((s != NULL) && (*s != '\0'))
    {
        sb_ch(sb, *s);
        s++;
    }
}

static void sb_u64(sb_t *sb, uint64_t v)
{
    char tmp[24];
    uint8_t n = 0u;

    if (v == 0u)
    {
        sb_ch(sb, '0');
        return;
    }
    while (v > 0u)
    {
        tmp[n++] = (char)('0' + (char)(v % 10u));
        v /= 10u;
    }
    while (n > 0u)
    {
        n--;
        sb_ch(sb, tmp[n]);
    }
}

static void sb_json_str(sb_t *sb, const char *s, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;

    sb_ch(sb, '"');
    for (i = 0u; i < len; i++)
    {
        uint8_t c = (uint8_t)s[i];
        if (c == (uint8_t)'"')
        {
            sb_str(sb, "\\\"");
        }
        else if (c == (uint8_t)'\\')
        {
            sb_str(sb, "\\\\");
        }
        else if (c < 0x20u)
        {
            sb_str(sb, "\\u00");
            sb_ch(sb, hex[(c >> 4) & 0x0Fu]);
            sb_ch(sb, hex[c & 0x0Fu]);
        }
        else
        {
            sb_ch(sb, (char)c);
        }
    }
    sb_ch(sb, '"');
}

/* ---- 严格 JSON 子集解析（RFC 8259 紧凑子集，docs/04 §2） ---- */

static int hex_val(char c)
{
    if ((c >= '0') && (c <= '9')) { return c - '0'; }
    if ((c >= 'a') && (c <= 'f')) { return c - 'a' + 10; }
    if ((c >= 'A') && (c <= 'F')) { return c - 'A' + 10; }
    return -1;
}

static int utf8_append(char *out, size_t cap, size_t *len, uint32_t cp)
{
    if ((cp == 0u) || (cp > 0x10FFFFu) || ((cp >= 0xD800u) && (cp <= 0xDFFFu)))
    {
        return -1;
    }
    if (cp < 0x80u)
    {
        if ((*len + 1u) >= cap) { return -1; }
        out[(*len)++] = (char)cp;
    }
    else if (cp < 0x800u)
    {
        if ((*len + 2u) >= cap) { return -1; }
        out[(*len)++] = (char)(0xC0u | (cp >> 6));
        out[(*len)++] = (char)(0x80u | (cp & 0x3Fu));
    }
    else if (cp < 0x10000u)
    {
        if ((*len + 3u) >= cap) { return -1; }
        out[(*len)++] = (char)(0xE0u | (cp >> 12));
        out[(*len)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[(*len)++] = (char)(0x80u | (cp & 0x3Fu));
    }
    else
    {
        if ((*len + 4u) >= cap) { return -1; }
        out[(*len)++] = (char)(0xF0u | (cp >> 18));
        out[(*len)++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[(*len)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[(*len)++] = (char)(0x80u | (cp & 0x3Fu));
    }
    return 0;
}

/* 解析 JSON 字符串；out 可为 NULL（仅校验/跳过）。 */
static int parse_json_string(const char **pp, const char *end, char *out, size_t cap, size_t *out_len)
{
    const char *p = *pp;
    size_t len = 0u;

    if ((p >= end) || (*p != '"'))
    {
        return -1;
    }
    p++;
    while (p < end)
    {
        uint8_t c = (uint8_t)*p++;
        if (c == (uint8_t)'"')
        {
            if (out != NULL)
            {
                if (len >= cap) { return -1; }
                out[len] = '\0';
            }
            if (out_len != NULL) { *out_len = len; }
            *pp = p;
            return 0;
        }
        if (c < 0x20u)
        {
            return -1;
        }
        if (c == (uint8_t)'\\')
        {
            uint32_t cp;
            if (p >= end) { return -1; }
            c = (uint8_t)*p++;
            switch (c)
            {
            case '"': cp = '"'; break;
            case '\\': cp = '\\'; break;
            case '/': cp = '/'; break;
            case 'b': cp = '\b'; break;
            case 'f': cp = '\f'; break;
            case 'n': cp = '\n'; break;
            case 'r': cp = '\r'; break;
            case 't': cp = '\t'; break;
            case 'u':
            {
                int i;
                uint32_t v = 0u;
                if ((size_t)(end - p) < 4u) { return -1; }
                for (i = 0; i < 4; i++)
                {
                    int h = hex_val(p[i]);
                    if (h < 0) { return -1; }
                    v = (v << 4) | (uint32_t)h;
                }
                p += 4;
                if ((v >= 0xD800u) && (v <= 0xDBFFu))
                {
                    uint32_t lo = 0u;
                    if (((size_t)(end - p) < 6u) || (p[0] != '\\') || (p[1] != 'u')) { return -1; }
                    for (i = 0; i < 4; i++)
                    {
                        int h = hex_val(p[2 + i]);
                        if (h < 0) { return -1; }
                        lo = (lo << 4) | (uint32_t)h;
                    }
                    if ((lo < 0xDC00u) || (lo > 0xDFFFu)) { return -1; }
                    p += 6;
                    cp = 0x10000u + ((v - 0xD800u) << 10) + (lo - 0xDC00u);
                }
                else if ((v >= 0xDC00u) && (v <= 0xDFFFu))
                {
                    return -1;
                }
                else
                {
                    cp = v;
                }
                if (out != NULL)
                {
                    if (utf8_append(out, cap, &len, cp) != 0) { return -1; }
                }
                continue;
            }
            default:
                return -1;
            }
            if (out != NULL)
            {
                if (len + 1u >= cap) { return -1; }
                out[len++] = (char)cp;
            }
            continue;
        }
        if (c < 0x80u)
        {
            if (out != NULL)
            {
                if (len + 1u >= cap) { return -1; }
                out[len++] = (char)c;
            }
            continue;
        }
        /* 校验并复制原始 UTF-8 多字节序列（禁止超长编码/代理区/越界）。 */
        {
            uint8_t need;
            uint32_t cp;
            uint32_t min_cp_bits;
            uint8_t k;
            uint8_t b;

            if ((c & 0xE0u) == 0xC0u) { need = 1u; cp = c & 0x1Fu; min_cp_bits = 0x80u; }
            else if ((c & 0xF0u) == 0xE0u) { need = 2u; cp = c & 0x0Fu; min_cp_bits = 0x800u; }
            else if ((c & 0xF8u) == 0xF0u) { need = 3u; cp = c & 0x07u; min_cp_bits = 0x10000u; }
            else { return -1; }
            if ((size_t)(end - p) < need) { return -1; }
            if (out != NULL)
            {
                if (len + need + 1u >= cap) { return -1; }
                out[len++] = (char)c;
            }
            for (k = 0u; k < need; k++)
            {
                b = (uint8_t)*p++;
                if ((b & 0xC0u) != 0x80u) { return -1; }
                if (out != NULL) { out[len++] = (char)b; }
                cp = (cp << 6) | (uint32_t)(b & 0x3Fu);
            }
            if ((cp < min_cp_bits) || (cp > 0x10FFFFu) || ((cp >= 0xD800u) && (cp <= 0xDFFFu)))
            {
                return -1;
            }
        }
    }
    return -1;
}

static int parse_uint(const char **pp, const char *end, uint64_t max, uint64_t *out)
{
    const char *p = *pp;
    uint64_t v = 0u;

    if (p >= end) { return -1; }
    if (*p == '0')
    {
        p++;
        if ((p < end) && (*p >= '0') && (*p <= '9')) { return -1; }
        *out = 0u;
        *pp = p;
        return 0;
    }
    if ((*p < '1') || (*p > '9')) { return -1; }
    while ((p < end) && (*p >= '0') && (*p <= '9'))
    {
        uint64_t d = (uint64_t)(*p - '0');
        if (v > ((max - d) / 10u)) { return -1; }
        v = v * 10u + d;
        p++;
    }
    *out = v;
    *pp = p;
    return 0;
}

static int expect_lit(const char **pp, const char *end, const char *lit)
{
    size_t n = strlen(lit);
    if ((size_t)(end - *pp) < n) { return -1; }
    if (memcmp(*pp, lit, n) != 0) { return -1; }
    *pp += n;
    return 0;
}

static int parse_payload(const char **pp, const char *end, const char *line_start, frame_t *fr)
{
    const char *p = *pp;

    if ((p >= end) || (*p != '{')) { return -1; }
    fr->payload_off = (uint16_t)(p - line_start);
    p++;
    if ((p < end) && (*p == '}'))
    {
        p++;
        fr->payload_len = (uint16_t)((p - line_start) - fr->payload_off);
        *pp = p;
        return 0;
    }
    for (;;)
    {
        char key[MAX_KEY_LEN + 1u];
        size_t klen = 0u;
        uint64_t num = 0u;
        uint8_t type;

        if (fr->nfields >= MAX_PAYLOAD_FIELDS) { return -1; }
        if (parse_json_string(&p, end, key, sizeof(key), &klen) != 0) { return -1; }
        if ((klen == 0u) || (klen > MAX_KEY_LEN)) { return -1; }
        if ((p >= end) || (*p != ':')) { return -1; }
        p++;
        if (p >= end) { return -1; }
        if (*p == '"')
        {
            size_t slen = 0u;
            /* 一个请求最多两个字符串字段：第 1 个进 long 缓冲 str，第 2 个进短缓冲 str2。
             * 覆盖 TEMPPW ADD(action,pin)/DEL(action,ref) 等双串 payload；超过两个拒绝。 */
            if (fr->str_idx1 < 0)
            {
                if (parse_json_string(&p, end, fr->str, sizeof(fr->str), &slen) != 0) { return -1; }
                fr->str_len = (uint16_t)slen;
                fr->str_idx1 = (int8_t)fr->nfields;
                fr->str_present = 1u;
            }
            else if (fr->str_idx2 < 0)
            {
                if (parse_json_string(&p, end, fr->str2, sizeof(fr->str2), &slen) != 0) { return -1; }
                fr->str2_len = (uint16_t)slen;
                fr->str_idx2 = (int8_t)fr->nfields;
            }
            else
            {
                return -1;
            }
            type = VAL_STR;
        }
        else if (*p == 't')
        {
            if (expect_lit(&p, end, "true") != 0) { return -1; }
            type = VAL_BOOL;
            num = 1u;
        }
        else if (*p == 'f')
        {
            if (expect_lit(&p, end, "false") != 0) { return -1; }
            type = VAL_BOOL;
            num = 0u;
        }
        else if (*p == 'n')
        {
            if (expect_lit(&p, end, "null") != 0) { return -1; }
            type = VAL_NULL;
        }
        else if ((*p >= '0') && (*p <= '9'))
        {
            if (parse_uint(&p, end, MAX_SAFE_INT, &num) != 0) { return -1; }
            type = VAL_UINT;
        }
        else
        {
            return -1;
        }
        memcpy(fr->f[fr->nfields].key, key, klen + 1u);
        fr->f[fr->nfields].type = type;
        fr->f[fr->nfields].num = num;
        fr->nfields++;

        if ((p < end) && (*p == ',')) { p++; continue; }
        if ((p < end) && (*p == '}')) { p++; break; }
        return -1;
    }
    fr->payload_len = (uint16_t)((p - line_start) - fr->payload_off);
    if (fr->payload_len > NET_BOARD_ARGS_MAX)
    {
        return -1;
    }
    *pp = p;
    return 0;
}

static int parse_record(const char *line, size_t len, frame_t *fr)
{
    const char *p = line;
    const char *end = line + len;
    char key[16];
    size_t klen = 0u;
    uint64_t num = 0u;
    int rc = -1;

    memset(fr, 0, sizeof(*fr));
    fr->str_idx1 = -1;
    fr->str_idx2 = -1;
    if ((len == 0u) || (len > (NET_BOARD_MAX_RECORD - 2u))) { return -1; }
    if ((p >= end) || (*p != '{')) { return -1; }
    p++;
    if (expect_lit(&p, end, "\"v\":") != 0) { return -1; }
    if ((parse_uint(&p, end, 6u, &num) != 0) || (num != 6u)) { return -1; }
    if (expect_lit(&p, end, ",\"id\":") != 0) { return -1; }
    if ((parse_uint(&p, end, MAX_SAFE_INT, &num) != 0) || (num == 0u)) { return -1; }
    fr->id = num;
    if (expect_lit(&p, end, ",\"kind\":") != 0) { return -1; }
    if (parse_json_string(&p, end, key, sizeof(key), &klen) != 0) { return -1; }
    if (strcmp(key, "request") == 0) { fr->kind = FRAME_REQUEST; }
    else if (strcmp(key, "reply") == 0) { fr->kind = FRAME_REPLY; }
    else if (strcmp(key, "error") == 0) { fr->kind = FRAME_ERROR; }
    else if (strcmp(key, "event") == 0) { fr->kind = FRAME_EVENT; }
    else { return -1; }
    if (expect_lit(&p, end, ",\"op\":") != 0) { return -1; }
    if (parse_json_string(&p, end, key, sizeof(key), &klen) != 0) { return -1; }
    if ((klen == 0u) || (klen >= sizeof(fr->op))) { return -1; }
    {
        size_t i;
        for (i = 0u; i < klen; i++)
        {
            if ((key[i] < 'A') || (key[i] > 'Z')) { return -1; }
        }
    }
    memcpy(fr->op, key, klen + 1u);
    if (expect_lit(&p, end, ",\"payload\":") != 0) { return -1; }
    if (parse_payload(&p, end, line, fr) != 0) { return -1; }

    if ((p < end) && (*p == ','))
    {
        p++;
        if (fr->kind != FRAME_EVENT) { return -1; }
        if (expect_lit(&p, end, "\"ts\":") != 0) { return -1; }
        if (parse_uint(&p, end, MAX_EVENT_TS, &num) != 0) { return -1; }
        fr->ts = num;
        fr->has_ts = 1u;
    }
    if ((p >= end) || (*p != '}')) { return -1; }
    p++;
    if (p != end) { return -1; }
    if ((fr->kind == FRAME_EVENT) != (fr->has_ts != 0u)) { return -1; }
    rc = 0;
    return rc;
}

/* ---- 入站字段校验 ---- */

static int field_is(const frame_t *fr, uint8_t idx, const char *key, uint8_t type)
{
    return (fr->f[idx].type == type) && (strcmp(fr->f[idx].key, key) == 0);
}

/* 取第 idx 个字段的字符串值（若该字段为字符串），返回指向缓冲的指针并写 *len；否则 NULL。 */
static const char *field_str(const frame_t *fr, uint8_t idx, uint16_t *len)
{
    if ((int8_t)idx == fr->str_idx1) { *len = fr->str_len; return fr->str; }
    if ((int8_t)idx == fr->str_idx2) { *len = fr->str2_len; return fr->str2; }
    *len = 0u;
    return NULL;
}

/* 临时码 ref：'t' + 16 位小写十六进制（长度 17），docs/04 §3。 */
static int temp_ref_valid(const char *s, size_t len)
{
    size_t i;
    if ((s == NULL) || (len != 17u) || (s[0] != 't')) { return 0; }
    for (i = 1u; i < 17u; i++)
    {
        char c = s[i];
        if (!(((c >= '0') && (c <= '9')) || ((c >= 'a') && (c <= 'f')))) { return 0; }
    }
    return 1;
}

static int is_digit(char c)
{
    return (c >= '0') && (c <= '9');
}

static int pin_valid(const char *s, size_t len)
{
    size_t i;
    if ((s == NULL) || (len < (size_t)LOCK_PIN_MIN_LEN) || (len > (size_t)LOCK_PIN_MAX_LEN))
    {
        return 0;
    }
    for (i = 0u; i < len; i++)
    {
        if (!is_digit(s[i])) { return 0; }
    }
    return 1;
}

static int uid_hex_valid(const char *s, size_t len)
{
    size_t i;
    if ((len != 8u) && (len != 14u) && (len != 20u)) { return 0; }
    for (i = 0u; i < len; i++)
    {
        char c = s[i];
        if (!(((c >= '0') && (c <= '9')) || ((c >= 'A') && (c <= 'F'))))
        {
            return 0;
        }
    }
    return 1;
}

static int uid_hex_parse(const char *s, uint8_t *out, uint8_t *len)
{
    size_t n = strlen(s);
    size_t i;

    if ((n != 8u) && (n != 14u) && (n != 20u)) { return -1; }
    for (i = 0u; i < n; i += 2u)
    {
        int hi = hex_val(s[i]);
        int lo = hex_val(s[i + 1u]);
        if ((hi < 0) || (lo < 0)) { return -1; }
        out[i / 2u] = (uint8_t)((hi << 4) | lo);
    }
    *len = (uint8_t)(n / 2u);
    return 0;
}

static int op_is_unimplemented(const char *op)
{
    static const char *const list[] = {
        "CARDCLR", "FPCLR", "CARD"
    };
    size_t i;
    for (i = 0u; i < (sizeof(list) / sizeof(list[0])); i++)
    {
        if (strcmp(op, list[i]) == 0) { return 1; }
    }
    return 0;
}

/* 人员编号字段：1..4294967295 的 JSON 整数（0/负数/字符串均非法）。 */
static int user_id_ok(const frame_t *fr, uint8_t idx, const char *key)
{
    return field_is(fr, idx, key, VAL_UINT) && (fr->f[idx].num >= 1u) &&
           (fr->f[idx].num <= 0xFFFFFFFFULL);
}

/* 可空人员编号字段：显式 JSON null 或 1..4294967295 整数；缺失/0/字符串/空串不代替 null。 */
static int nullable_user_id_ok(const frame_t *fr, uint8_t idx)
{
    if (field_is(fr, idx, "userId", VAL_NULL)) { return 1; }
    return user_id_ok(fr, idx, "userId");
}

/* USER 动作字符串比较（str 承载第一个字符串字段 action）。 */
static int action_is(const frame_t *fr, const char *name, size_t nlen)
{
    return (fr->str_idx1 == 0) && field_is(fr, 0u, "action", VAL_STR) &&
           ((size_t)fr->str_len == nlen) && (memcmp(fr->str, name, nlen) == 0);
}

/* 姓名：UTF-8 1..96 字节（24 码点最宽 96 B），不截断；字符集由 lock_access 复核（失败回 7）。 */
static int name_field_ok(const frame_t *fr, uint8_t idx)
{
    uint16_t nl = 0u;
    const char *nv;

    if (!field_is(fr, idx, "name", VAL_STR)) { return 0; }
    nv = field_str(fr, idx, &nl);
    if ((nv == NULL) || (nl == 0u) || (nl > (uint16_t)NET_BOARD_NAME_MAX)) { return 0; }
    return 1;
}

/* v0.6.0 人员管理与绑定帧校验：合法返回 0；业务参数非法返回 7（已登录回 7，未登录回 8）；
 * 结构/类型非法则返回 7 同样走参数错误路径（不执行、不改状态）。 */
static int validate_people_request(const frame_t *fr)
{
    const char *op = fr->op;
    uint8_t n = fr->nfields;

    if (strcmp(op, "USER") == 0)
    {
        if (n == 0u) { return 7; }
        /* 旧按号查询：{"userId":100} */
        if (field_is(fr, 0u, "userId", VAL_UINT) || field_is(fr, 0u, "userId", VAL_NULL) ||
            field_is(fr, 0u, "userId", VAL_STR))
        {
            return user_id_ok(fr, 0u, "userId") ? 0 : 7;
        }
        if (!field_is(fr, 0u, "action", VAL_STR) || (fr->str_idx1 != 0)) { return 7; }
        if (action_is(fr, "LIST", 4u))
        {
            return (n == 1u) ? 0 : 7;
        }
        if (action_is(fr, "ADD", 3u) || action_is(fr, "RENAME", 6u))
        {
            if ((n == 3u) && user_id_ok(fr, 1u, "userId") && name_field_ok(fr, 2u)) { return 0; }
            return 7;
        }
        if (action_is(fr, "NEXT", 4u))
        {
            if (n == 1u) { return 0; }
            if ((n == 2u) && user_id_ok(fr, 1u, "afterUserId")) { return 0; }
            return 7;
        }
        if (action_is(fr, "SET_ENABLED", 11u))
        {
            if ((n == 3u) && user_id_ok(fr, 1u, "userId") &&
                field_is(fr, 2u, "enabled", VAL_BOOL))
            {
                return 0;
            }
            return 7;
        }
        if (action_is(fr, "DEL", 3u))
        {
            if ((n == 2u) && user_id_ok(fr, 1u, "userId")) { return 0; }
            return 7;
        }
        return 7;
    }
    if (strcmp(op, "CARDBIND") == 0)
    {
        if ((n == 2u) && field_is(fr, 0u, "uid", VAL_STR) &&
            uid_hex_valid(fr->str, (size_t)fr->str_len) && nullable_user_id_ok(fr, 1u))
        {
            return 0;
        }
        return 7;
    }
    if (strcmp(op, "FPBIND") == 0)
    {
        if ((n == 2u) && field_is(fr, 0u, "page", VAL_UINT) && (fr->f[0].num <= 999u) &&
            nullable_user_id_ok(fr, 1u))
        {
            return 0;
        }
        return 7;
    }
    if (strcmp(op, "PINBIND") == 0)
    {
        if ((n == 1u) && (field_is(fr, 0u, "userId", VAL_NULL) || user_id_ok(fr, 0u, "userId")))
        {
            return 0;
        }
        return 7;
    }
    return -1;
}

/* 校验并返回 0=合法可处理；-1=结构非法（丢弃不回显）；1=已知未实现；7=游标越界。 */
static int validate_request(const frame_t *fr)
{
    const char *op = fr->op;
    uint8_t n = fr->nfields;

    if (strcmp(op, "PING") == 0 || strcmp(op, "STAT") == 0 ||
        strcmp(op, "FPADD") == 0 || strcmp(op, "UNLOCK") == 0 ||
        strcmp(op, "PWINFO") == 0 || strcmp(op, "CARDS") == 0 ||
        strcmp(op, "FPCNT") == 0)
    {
        return (n == 0u) ? 0 : -1;
    }
    if ((strcmp(op, "CARDLIST") == 0) || (strcmp(op, "FPLIST") == 0))
    {
        int fp = (op[0] == 'F');
        if (n == 0u) { return 0; }
        if ((n != 1u) || !field_is(fr, 0u, fp ? "afterPage" : "offset", VAL_UINT)) { return -1; }
        return (fr->f[0].num <= (fp ? 999u : 255u)) ? 0 : 7;
    }
    if (strcmp(op, "TIME") == 0)
    {
        if ((n == 1u) && field_is(fr, 0u, "unixSec", VAL_UINT) && (fr->f[0].num <= 0xFFFFFFFFULL))
        {
            return 0;
        }
        return -1;
    }
    if (strcmp(op, "SYNC") == 0)
    {
        if ((n == 1u) && field_is(fr, 0u, "afterEventId", VAL_UINT))
        {
            return 0;
        }
        return -1;
    }
    if ((strcmp(op, "AUTH") == 0) || (strcmp(op, "SETAPW") == 0))
    {
        if ((n == 1u) && field_is(fr, 0u, "password", VAL_STR) && (fr->str_len <= 256u))
        {
            return 0; /* AUTH 登录 / SETAPW 改密：均为合法单参数 password 帧 */
        }
        return -1;
    }
    if (strcmp(op, "SETPW") == 0)
    {
        if ((n == 1u) && field_is(fr, 0u, "pin", VAL_STR) && pin_valid(fr->str, fr->str_len))
        {
            return 0;
        }
        if ((n == 2u) && field_is(fr, 0u, "pin", VAL_STR) && pin_valid(fr->str, fr->str_len) &&
            field_is(fr, 1u, "userId", VAL_UINT) && (fr->f[1].num >= 1u) &&
            (fr->f[1].num <= 0xFFFFFFFFULL))
        {
            return 0;
        }
        return -1;
    }
    if (strcmp(op, "CARDADD") == 0)
    {
        if (n == 0u) { return 0; }
        if ((n == 1u) && field_is(fr, 0u, "userId", VAL_UINT) &&
            (fr->f[0].num >= 1u) && (fr->f[0].num <= 0xFFFFFFFFULL))
        {
            return 0;
        }
        return -1;
    }
    if (strcmp(op, "CARDDEL") == 0)
    {
        if ((n == 1u) && field_is(fr, 0u, "uid", VAL_STR) && uid_hex_valid(fr->str, fr->str_len))
        {
            return 0;
        }
        return -1;
    }
    if (strcmp(op, "FPDEL") == 0)
    {
        if ((n == 1u) && field_is(fr, 0u, "page", VAL_UINT) && (fr->f[0].num <= 999u))
        {
            return 0;
        }
        return -1;
    }
    if (strcmp(op, "MODE") == 0)
    {
        uint16_t ml = 0u;
        const char *mv = field_str(fr, 0u, &ml);
        if (field_is(fr, 0u, "mode", VAL_STR) && (mv != NULL) &&
            (ml == 4u) && (memcmp(mv, "PEEK", 4u) == 0))
        {
            if (n == 1u) { return 0; } /* PEEK 查询 */
            if ((n == 2u) && field_is(fr, 1u, "enabled", VAL_BOOL)) { return 0; } /* PEEK 设置 */
        }
        return -1;
    }
    if (strcmp(op, "TEMPPW") == 0)
    {
        uint16_t pl = 0u;
        const char *pv;
        uint16_t al = 0u;
        const char *act;
        /* 按索引读详情：payload {"index":0..31}，无 action 字符串。 */
        if ((n == 1u) && field_is(fr, 0u, "index", VAL_UINT))
        {
            return (fr->f[0].num <= 31u) ? 0 : -1;
        }
        act = field_str(fr, 0u, &al);
        if (!field_is(fr, 0u, "action", VAL_STR) || (act == NULL)) { return -1; }
        if (strcmp(act, "ADD") == 0)
        {
            pv = field_str(fr, 1u, &pl);
            if ((n == 4u) && field_is(fr, 1u, "pin", VAL_STR) && (pv != NULL) &&
                pin_valid(pv, (size_t)pl) &&
                field_is(fr, 2u, "expireSec", VAL_UINT) && (fr->f[2].num <= 0xFFFFFFFFULL) &&
                field_is(fr, 3u, "maxUses", VAL_UINT) && (fr->f[3].num <= 255u))
            {
                return 0;
            }
            return -1;
        }
        if ((strcmp(act, "LIST") == 0) || (strcmp(act, "CLR") == 0))
        {
            return (n == 1u) ? 0 : -1;
        }
        if (strcmp(act, "DEL") == 0)
        {
            pv = field_str(fr, 1u, &pl);
            if ((n == 2u) && field_is(fr, 1u, "ref", VAL_STR) && (pv != NULL) &&
                temp_ref_valid(pv, (size_t)pl))
            {
                return 0;
            }
            return -1;
        }
        return -1;
    }
    if (op_is_unimplemented(op))
    {
        return 1;
    }
    if ((strcmp(op, "USER") == 0) || (strcmp(op, "CARDBIND") == 0) ||
        (strcmp(op, "FPBIND") == 0) || (strcmp(op, "PINBIND") == 0))
    {
        return validate_people_request(fr);
    }
    return -1;
}

/* ---- 出站编码与队列 ---- */

static void queue_flush(net_board_t *nb)
{
    while ((nb->out_count > 0u) && (nb->fatal == 0u))
    {
        size_t contig = (size_t)(NET_BOARD_OUT_BUF_SIZE - nb->out_tail);
        size_t send_len = 0u;
        size_t i;
        int rc;

        if (contig > (size_t)nb->out_count)
        {
            contig = (size_t)nb->out_count;
        }
        /*
         * 每次只把「一条完整记录」交给 TLS 层：mbedtls_ssl_write 返回 WANT_WRITE 时
         * 调用方必须用相同缓冲与长度重试；若把后续新排队的记录拼进来重试，会破坏
         * mbedtls 的出站记录状态（实测表现为 SYNC 应答丢失/事件重复）。
         */
        for (i = 0u; i < contig; i++)
        {
            send_len++;
            if (nb->out_buf[(nb->out_tail + i) % NET_BOARD_OUT_BUF_SIZE] == (uint8_t)'\n')
            {
                break;
            }
        }
        if (nb->ops.write == NULL)
        {
            nb->fatal = 1u;
            break;
        }
        rc = nb->ops.write(nb->ops.user, &nb->out_buf[nb->out_tail], send_len);
        if (rc > 0)
        {
            size_t used = (size_t)rc;
            if (used > send_len) { used = send_len; }
            nb->out_tail = (uint16_t)((nb->out_tail + used) % NET_BOARD_OUT_BUF_SIZE);
            nb->out_count = (uint16_t)(nb->out_count - used);
            if (used < send_len)
            {
                break; /* 部分写入：下一拍继续剩余字节（新的一次 ssl_write） */
            }
        }
        else if (rc == 0)
        {
            break;
        }
        else
        {
            nb->fatal = 1u;
            break;
        }
    }
}

static int out_queue(net_board_t *nb, const uint8_t *data, size_t len)
{
    size_t i;

    if ((nb == NULL) || (data == NULL) || (len == 0u))
    {
        return -1;
    }
    if ((size_t)nb->out_count + len > (size_t)NET_BOARD_OUT_BUF_SIZE)
    {
        nb->stat_dropped++;
        return -1;
    }
    for (i = 0u; i < len; i++)
    {
        nb->out_buf[nb->out_head] = data[i];
        nb->out_head = (uint16_t)((nb->out_head + 1u) % NET_BOARD_OUT_BUF_SIZE);
    }
    nb->out_count = (uint16_t)(nb->out_count + len);
    nb->stat_frames_out++;
    return 0;
}

static uint16_t out_free(const net_board_t *nb)
{
    return (uint16_t)(NET_BOARD_OUT_BUF_SIZE - nb->out_count);
}

static int encode_frame(net_board_t *nb, uint64_t id, const char *kind, const char *op,
                        const char *payload, uint64_t ts, int has_ts,
                        char *out, size_t cap, size_t *out_len)
{
    sb_t sb;

    (void)nb;
    sb_init(&sb, out, cap);
    sb_ch(&sb, 0x1E);
    sb_str(&sb, "{\"v\":6,\"id\":");
    sb_u64(&sb, id);
    sb_str(&sb, ",\"kind\":\"");
    sb_str(&sb, kind);
    sb_str(&sb, "\",\"op\":\"");
    sb_str(&sb, op);
    sb_str(&sb, "\",\"payload\":");
    sb_str(&sb, payload);
    if (has_ts != 0)
    {
        sb_str(&sb, ",\"ts\":");
        sb_u64(&sb, ts);
    }
    sb_str(&sb, "}\n");
    if ((sb.err != 0u) || (sb.len > (NET_BOARD_MAX_RECORD - 1u)))
    {
        return -1;
    }
    *out_len = sb.len;
    return 0;
}

#define LIST_ROWS 0xffffu

static int list_payload(char *buf, size_t cap, int fp, const lock_credential_page_t *rows)
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned j, k;
    int cursor = -1;
    sb_t sb;
    sb_init(&sb, buf, cap);
    sb_str(&sb, "{\"items\":[");
    for (j = 0u; j < rows->count; j++)
    {
        const lock_credential_item_t *r = &rows->items[j];
        if (j != 0u) { sb_ch(&sb, ','); }
        if (fp)
        {
            if (((int)r->page <= cursor) || (r->page > 999u)) { sb.err = 1u; break; }
            cursor = (int)r->page;
            sb_str(&sb, "{\"page\":");
            sb_u64(&sb, r->page);
        }
        else
        {
            if ((r->uid_len != 4u) && (r->uid_len != 7u) && (r->uid_len != 10u))
            { sb.err = 1u; break; }
            sb_str(&sb, "{\"uid\":\"");
            for (k = 0u; k < r->uid_len; k++)
            {
                sb_ch(&sb, hex[r->uid[k] >> 4]);
                sb_ch(&sb, hex[r->uid[k] & 15u]);
            }
            sb_ch(&sb, '"');
        }
        sb_str(&sb, ",\"userId\":");
        if (r->user_id == 0u) { sb_str(&sb, "null"); }
        else { sb_u64(&sb, r->user_id); }
        sb_ch(&sb, '}');
    }
    sb_str(&sb, "]}");
    return (sb.err == 0u) ? 0 : -1;
}

static net_board_cache_entry_t *cache_alloc(net_board_t *nb, uint64_t seq, const char *op,
                                             const char *payload, uint16_t payload_len)
{
    net_board_cache_entry_t *e;
    e = &nb->cache[nb->cache_next % NET_BOARD_CACHE_DEPTH];
    nb->cache_next = (uint8_t)((nb->cache_next + 1u) % NET_BOARD_CACHE_DEPTH);
    memset(e, 0, sizeof(*e));
    e->seq = seq;
    strncpy(e->op, op, sizeof(e->op) - 1u);
    e->payload_len = payload_len;
    memcpy(e->payload, payload, payload_len);
    return e;
}

static void cache_store(net_board_t *nb, uint64_t seq, const char *op,
                        const char *payload, uint16_t payload_len,
                        const char *wire, size_t wire_len)
{
    net_board_cache_entry_t *e;
    if ((payload_len > NET_BOARD_ARGS_MAX) || (wire_len > NET_BOARD_REPLY_MAX)) { return; }
    e = cache_alloc(nb, seq, op, payload, payload_len);
    e->wire_len = (uint16_t)wire_len;
    memcpy(e->reply.wire, wire, wire_len);
}

/* 发送应答并缓存（供重复请求回放）。 */
static void respond_raw(net_board_t *nb, uint64_t seq, const char *op,
                        const char *req_payload, uint16_t req_payload_len,
                        int is_error, const char *resp_payload)
{
    char wire[NET_BOARD_WIRE_MAX];
    size_t wlen = 0u;

    if (encode_frame(nb, seq, is_error ? "error" : "reply", op, resp_payload,
                     0u, 0, wire, sizeof(wire), &wlen) != 0)
    {
        nb->fatal = 1u;
        return;
    }
    if (out_queue(nb, (const uint8_t *)wire, wlen) != 0)
    {
        /* 出站缓冲满：链路失步，断开重建（不静默丢帧）。 */
        nb->fatal = 1u;
        return;
    }
    cache_store(nb, seq, op, req_payload, req_payload_len, wire, wlen);
}

static void respond_reply(net_board_t *nb, uint64_t seq, const char *op,
                          const char *req_payload, uint16_t req_payload_len,
                          const char *resp_payload)
{
    respond_raw(nb, seq, op, req_payload, req_payload_len, 0, resp_payload);
}

static void respond_error(net_board_t *nb, uint64_t seq, const char *op,
                          const char *req_payload, uint16_t req_payload_len,
                          unsigned code)
{
    char payload[24];
    sb_t sb;

    sb_init(&sb, payload, sizeof(payload));
    sb_str(&sb, "{\"code\":");
    sb_u64(&sb, (uint64_t)code);
    sb_ch(&sb, '}');
    respond_raw(nb, seq, op, req_payload, req_payload_len, 1, payload);
}

/* 仅回错误、不缓存（用于重复序号冲突）。 */
static void respond_conflict(net_board_t *nb, uint64_t seq, const char *op)
{
    char wire[NET_BOARD_WIRE_MAX];
    char payload[24];
    size_t wlen = 0u;
    sb_t sb;

    sb_init(&sb, payload, sizeof(payload));
    sb_str(&sb, "{\"code\":10}");
    if (encode_frame(nb, seq, "error", op, payload, 0u, 0, wire, sizeof(wire), &wlen) != 0)
    {
        nb->fatal = 1u;
        return;
    }
    if (out_queue(nb, (const uint8_t *)wire, wlen) != 0)
    {
        nb->fatal = 1u;
    }
}

static int cache_find(net_board_t *nb, uint64_t seq, const char *op,
                      const char *payload, uint16_t payload_len,
                      char *out_wire, size_t *out_wire_len, int *found)
{
    uint8_t i;

    *found = 0;
    for (i = 0u; i < NET_BOARD_CACHE_DEPTH; i++)
    {
        net_board_cache_entry_t *e = &nb->cache[i];
        if ((e->wire_len == 0u) || (e->seq != seq))
        {
            continue;
        }
        *found = 1;
        if ((strcmp(e->op, op) == 0) && (e->payload_len == payload_len) &&
            (memcmp(e->payload, payload, payload_len) == 0))
        {
            if (e->wire_len == LIST_ROWS)
            {
                char buf[NET_BOARD_WIRE_MAX];
                if (list_payload(buf, sizeof(buf), op[0] == 'F', &e->reply.rows) != 0) { return -1; }
                return encode_frame(nb, seq, "reply", op, buf, 0u, 0,
                                    out_wire, NET_BOARD_WIRE_MAX, out_wire_len);
            }
            memcpy(out_wire, e->reply.wire, e->wire_len);
            *out_wire_len = e->wire_len;
            return 0;
        }
        return -1;
    }
    return 0;
}

/* ---- 事件编码 ---- */

static int event_encode(net_board_t *nb, const net_board_event_t *ev, uint32_t now_ms)
{
    char wire[NET_BOARD_WIRE_MAX];
    char payload[160];
    size_t wlen = 0u;
    uint64_t ts;
    sb_t sb;
    uint8_t trusted = 0u;

    (void)now_ms;
    if ((ev == NULL) || (ev->id == 0u) || (ev->id > MAX_SAFE_INT))
    {
        return -1;
    }
    ts = (ev->time_trusted != 0u) ? ev->occurred_ms : 0u;
    if (ts > MAX_EVENT_TS)
    {
        ts = 0u;
    }

    sb_init(&sb, payload, sizeof(payload));
    if (ev->kind == NET_BOARD_EV_ALERT)
    {
        /* 门久开告警（docs/04 §4.2）：{"type":"door_long","status":"active|recovered"[,"refId":N]}。
         * 与认证事件共享事件号序列；SYNC 回放 count 已含 ALERT（由事件窗口提供）。 */
        if (ev->alert_status > 1u)
        {
            return -1;
        }
        sb_str(&sb, "{\"type\":\"door_long\",\"status\":\"");
        sb_str(&sb, (ev->alert_status != 0u) ? "recovered" : "active");
        sb_ch(&sb, '"');
        if (ev->alert_status != 0u)
        {
            sb_str(&sb, ",\"refId\":");
            sb_u64(&sb, ev->ref_id);
        }
        sb_ch(&sb, '}');
        if ((sb.err != 0u) ||
            (encode_frame(nb, ev->id, "event", "ALERT", payload, ts, 1,
                          wire, sizeof(wire), &wlen) != 0))
        {
            return -1;
        }
    }
    else if (ev->kind == NET_BOARD_EV_UNLOCK)
    {
        if ((ev->method != 'P') && (ev->method != 'R') && (ev->method != 'F') &&
            (ev->method != 'U') && (ev->method != 'T'))
        {
            return -1;
        }
        sb_str(&sb, "{\"method\":\"");
        sb_ch(&sb, ev->method);
        sb_ch(&sb, '"');
        if (ev->method == 'R')
        {
            static const char hex[] = "0123456789ABCDEF";
            uint8_t i;
            if ((ev->uid_len != 4u) && (ev->uid_len != 7u) && (ev->uid_len != 10u))
            {
                return -1;
            }
            sb_str(&sb, ",\"uid\":\"");
            for (i = 0u; i < ev->uid_len; i++)
            {
                sb_ch(&sb, hex[(ev->uid[i] >> 4) & 0x0Fu]);
                sb_ch(&sb, hex[ev->uid[i] & 0x0Fu]);
            }
            sb_ch(&sb, '"');
        }
        else if (ev->method == 'F')
        {
            if (ev->page > 999u) { return -1; }
            sb_str(&sb, ",\"page\":");
            sb_u64(&sb, (uint64_t)ev->page);
        }
        if (ev->person_id != 0u)
        {
            sb_str(&sb, ",\"userId\":");
            sb_u64(&sb, (uint64_t)ev->person_id);
        }
        sb_ch(&sb, '}');
        if (encode_frame(nb, ev->id, "event", "UNLOCK", payload, ts, 1,
                         wire, sizeof(wire), &wlen) != 0)
        {
            return -1;
        }
    }
    else if (ev->kind == NET_BOARD_EV_DENY)
    {
        if ((ev->method != 'P') && (ev->method != 'R') && (ev->method != 'F') &&
            (ev->method != 'U') && (ev->method != 'T'))
        {
            return -1;
        }
        sb_str(&sb, "{\"method\":\"");
        sb_ch(&sb, ev->method);
        sb_str(&sb, "\",\"userId\":");
        if (ev->person_id == 0u)
        {
            sb_str(&sb, "null");
        }
        else
        {
            sb_u64(&sb, (uint64_t)ev->person_id);
        }
        sb_ch(&sb, '}');
        if (encode_frame(nb, ev->id, "event", "DENY", payload, ts, 1,
                         wire, sizeof(wire), &wlen) != 0)
        {
            return -1;
        }
    }
    else
    {
        return -1;
    }
    if (out_queue(nb, (const uint8_t *)wire, wlen) != 0)
    {
        return -1;
    }
    nb->stat_events_sent++;
    (void)trusted;
    return 0;
}

static int terminal_event(net_board_t *nb, const char *op, int ok,
                          const char *detail, unsigned code, uint32_t now_ms)
{
    net_board_event_t ev;
    char payload[120];
    char wire[NET_BOARD_WIRE_MAX];
    size_t wlen = 0u;
    uint64_t eid = 0u;
    uint64_t ts = 0u;
    uint8_t trusted = 0u;
    sb_t sb;

    (void)now_ms;
    if ((nb->ops.event_reserve == NULL) || (nb->ops.event_reserve(nb->ops.user, &eid) != 0) ||
        (eid == 0u))
    {
        nb->stat_dropped++;
        return -1;
    }
    if (nb->ops.utc_ms != NULL)
    {
        ts = nb->ops.utc_ms(nb->ops.user, &trusted);
        if ((trusted == 0u) || (ts > MAX_EVENT_TS))
        {
            ts = 0u;
        }
    }
    sb_init(&sb, payload, sizeof(payload));
    if (ok != 0)
    {
        sb_str(&sb, "{\"status\":\"OK\",\"");
        if (strcmp(op, "CARDADD") == 0)
        {
            sb_str(&sb, "uid\":\"");
            sb_str(&sb, detail);
            sb_str(&sb, "\"}");
        }
        else
        {
            sb_str(&sb, "page\":");
            sb_str(&sb, detail);
            sb_ch(&sb, '}');
        }
    }
    else
    {
        sb_str(&sb, "{\"status\":\"FAIL\",\"code\":");
        sb_u64(&sb, (uint64_t)code);
        sb_ch(&sb, '}');
    }
    if ((sb.err != 0u) ||
        (encode_frame(nb, eid, "event", op, payload, ts, 1, wire, sizeof(wire), &wlen) != 0))
    {
        nb->stat_dropped++;
        return -1;
    }
    if (out_queue(nb, (const uint8_t *)wire, wlen) != 0)
    {
        return -1;
    }
    if (eid > nb->event_cursor)
    {
        nb->event_cursor = eid;
    }
    nb->stat_events_sent++;
    (void)ev;
    return 0;
}

/* ---- 会话与锁定 ---- */

static void close_admin_session(net_board_t *nb)
{
    uint32_t sid = nb->admin_session;

    nb->admin_session = 0u;
    nb->admin_at_ms = 0u;
    if ((sid != 0u) && (nb->ops.session_close != NULL))
    {
        nb->ops.session_close(nb->ops.user, sid);
    }
}

static void touch_admin(net_board_t *nb, uint32_t now_ms)
{
    if (nb->admin_session != 0u)
    {
        nb->admin_at_ms = now_ms;
    }
}

static int admin_valid(net_board_t *nb, uint32_t now_ms)
{
    if (nb->admin_session == 0u)
    {
        return 0;
    }
    if ((uint32_t)(now_ms - nb->admin_at_ms) >= NET_BOARD_SESSION_MS)
    {
        close_admin_session(nb);
        return 0;
    }
    return 1;
}

static int lock_is_active(net_board_t *nb, uint32_t now_ms)
{
    uint8_t trusted = 0u;
    uint64_t now_utc_ms = 0u;
    uint32_t now_unix = 0u;

    if ((nb->lock_until_ms != 0u) && ((int32_t)(now_ms - nb->lock_until_ms) < 0))
    {
        return 1;
    }
    if (nb->lock_until_unix == 0u)
    {
        return 0;
    }
    if (nb->ops.utc_ms == NULL)
    {
        return 0;
    }
    now_utc_ms = nb->ops.utc_ms(nb->ops.user, &trusted);
    if ((trusted == 0u) || (now_utc_ms == 0u))
    {
        return 0; /* 无时间基准时仅依赖单调锁定时器（重连后仍受进程内计时保护） */
    }
    now_unix = (uint32_t)(now_utc_ms / 1000u);
    if (now_unix < nb->lock_until_unix)
    {
        return 1;
    }
    /* 锁定期满：清除持久锁定。 */
    nb->lock_until_unix = 0u;
    nb->lock_until_ms = 0u;
    nb->auth_fails = 0u;
    if (nb->ops.lockout_save != NULL)
    {
        (void)nb->ops.lockout_save(nb->ops.user, nb->auth_fails, nb->lock_until_unix);
    }
    return 0;
}

/* ---- 管理操作 ---- */

/* SETAPW 新口令策略校验（docs/04 §3）：15～64 个 Unicode 码点，允许空格但拒绝纯空白、
 * 控制符与无效 UTF-8/代理项；逐码点计数，绝不按字节截断。返回 1=合法。 */
static int admin_password_valid(const char *s, size_t n)
{
    size_t i = 0u;
    uint32_t points = 0u;
    int has_nonspace = 0;

    if ((s == NULL) || (n == 0u)) { return 0; }
    while (i < n)
    {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;

        if (c < 0x80u) { cp = c; i += 1u; }
        else if ((c & 0xE0u) == 0xC0u)
        {
            if ((i + 1u) >= n) { return 0; }
            cp = ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(s[i + 1u] & 0x3Fu);
            if (cp < 0x80u) { return 0; }
            i += 2u;
        }
        else if ((c & 0xF0u) == 0xE0u)
        {
            if ((i + 2u) >= n) { return 0; }
            cp = ((uint32_t)(c & 0x0Fu) << 12) | ((uint32_t)(s[i + 1u] & 0x3Fu) << 6) |
                 (uint32_t)(s[i + 2u] & 0x3Fu);
            if ((cp < 0x800u) || ((cp >= 0xD800u) && (cp <= 0xDFFFu))) { return 0; }
            i += 3u;
        }
        else if ((c & 0xF8u) == 0xF0u)
        {
            if ((i + 3u) >= n) { return 0; }
            cp = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(s[i + 1u] & 0x3Fu) << 12) |
                 ((uint32_t)(s[i + 2u] & 0x3Fu) << 6) | (uint32_t)(s[i + 3u] & 0x3Fu);
            if ((cp < 0x10000u) || (cp > 0x10FFFFu)) { return 0; }
            i += 4u;
        }
        else { return 0; }

        if ((cp < 0x20u) || (cp == 0x7Fu)) { return 0; } /* 控制符 */
        if (cp != 0x20u) { has_nonspace = 1; }
        points += 1u;
    }
    if ((points < 15u) || (points > 64u)) { return 0; }
    return has_nonspace;
}

static unsigned map_setpw_rc(int32_t rc)
{
    if (rc == -8) { return 8u; }
    if (rc == -1) { return 7u; }
    if (rc == -3) { return 13u; }
    if (rc == -4) { return 10u; }
    return 1u;
}

static unsigned map_card_op_rc(int32_t rc)
{
    if (rc == -8) { return 8u; }
    if (rc == -1) { return 7u; }
    if (rc == -3) { return 4u; }
    if (rc == -4) { return 10u; }
    return 1u;
}

static unsigned map_fp_del_rc(int32_t rc)
{
    if (rc == -8) { return 8u; }
    if (rc == -1) { return 7u; }
    if (rc == -3) { return 5u; }
    if (rc == -4) { return 10u; }
    return 1u;
}

static unsigned card_terminal_code(int32_t rc)
{
    if (rc == -8) { return 8u; }
    if (rc == -1) { return 7u; }
    if (rc == -23) { return 1u; }
    if (rc == -2) { return 3u; }
    if (rc == -3) { return 13u; }
    if (rc == -4) { return 10u; }
    return 2u;
}

static unsigned fp_terminal_code(int32_t rc)
{
    if (rc == -8) { return 8u; }
    if (rc == -1) { return 7u; }
    if (rc == -23) { return 1u; }
    if (rc == -2) { return 5u; }
    if (rc == -3) { return 13u; }
    if (rc == -4) { return 10u; }
    return 5u;
}

static unsigned map_unlock_rc(int32_t rc)
{
    if (rc == -8) { return 8u; }
    if (rc == -1) { return 7u; }
    return 1u; /* -23 BUSY 及其他未列错误 */
}

/* MODE：查询/设置仅返回 0 或 lock_access_rc_t 负值（docs/04 §5）。 */
static unsigned map_mode_rc(int32_t rc)
{
    if (rc == 0) { return 0u; }
    if (rc == -8) { return 8u; }
    if ((rc == -1) || (rc == -7)) { return 7u; } /* ARG / TIME */
    return 1u;
}

/* TEMPPW：rc 可为正值 lock_pin_temp_status_t（1..9）或负值 lock_access_rc_t / LOCK_INTEG_ADMIN_ERR_*。
 * 映射到 docs/04 §5：PARAM/TIME/EXPIRED→7，FULL→12，重复/包含冲突→10，NOT_FOUND→4，其余 BUSY→1。 */
static unsigned map_temp_rc(int32_t rc)
{
    if (rc == 0) { return 0u; }
    if (rc > 0)
    {
        switch (rc)
        {
        case 1: case 2: case 3: return 7u;  /* PARAM / TIME / EXPIRED */
        case 4: return 12u;                 /* FULL（有效项已满 32，TEMP_FULL） */
        case 5: case 6: return 10u;         /* DUPLICATE_NORMAL / DUPLICATE_TEMP */
        case 7: case 8: return 1u;          /* VERIFIER / RANDOM 不可用 → BUSY，绝不回成功 */
        case 9: return 4u;                  /* NOT_FOUND */
        default: return 1u;
        }
    }
    if (rc == -8) { return 8u; }            /* AUTH */
    if ((rc == -1) || (rc == -7)) { return 7u; } /* ARG / TIME */
    if (rc == -3) { return 4u; }            /* NOTFOUND（TEMP_GET/DEL） */
    if (rc == -4) { return 10u; }           /* CONFLICT */
    return 1u;                              /* STATE/BUSY/CANCELLED/... → BUSY */
}

static int start_pending(net_board_t *nb, const frame_t *fr, uint32_t now_ms,
                         uint8_t op, uint8_t reply_sent, int submit_rc,
                         const char *req_payload, uint16_t req_payload_len)
{
    if (submit_rc != 0)
    {
        unsigned code = (submit_rc == -2) ? 1u : ((submit_rc == -1) ? 7u : 1u);
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, code);
        return -1;
    }
    nb->pending_valid = 1u;
    nb->pending_reply_sent = reply_sent;
    nb->pending_op = op;
    nb->pending_seq = (uint32_t)fr->id;
    nb->pending_req_id = nb->next_req_id;
    nb->pending_payload_len = req_payload_len;
    if (req_payload_len <= NET_BOARD_ARGS_MAX)
    {
        memcpy(nb->pending_payload, req_payload, req_payload_len);
    }
    nb->pending_started_ms = now_ms;
    return 0;
}

static void handle_auth(net_board_t *nb, const frame_t *fr, uint32_t now_ms,
                        const char *req_payload, uint16_t req_payload_len)
{
    int vr;
    uint32_t new_sid;

    if (lock_is_active(nb, now_ms))
    {
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 11u);
        return;
    }
    vr = (nb->ops.password_verify != NULL)
             ? nb->ops.password_verify(nb->ops.user, fr->str, (size_t)fr->str_len)
             : 0;
    if (vr == 1)
    {
        uint8_t trusted = 0u;
        uint64_t utc_ms = 0u;

        nb->auth_fails = 0u;
        nb->lock_until_ms = 0u;
        nb->lock_until_unix = 0u;
        if (nb->ops.lockout_save != NULL)
        {
            (void)nb->ops.lockout_save(nb->ops.user, nb->auth_fails, nb->lock_until_unix);
        }
        nb->session_counter++;
        new_sid = (uint32_t)((now_ms * 2654435761u) ^ (nb->session_counter * 2246822519u) ^ 0x5A17u);
        if (new_sid == 0u) { new_sid = 1u; }
        if (new_sid == nb->admin_session) { new_sid++; }
        if ((nb->ops.session_open != NULL) &&
            (nb->ops.session_open(nb->ops.user, new_sid, NET_BOARD_ADMIN_OP_MASK) != 0))
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 1u);
            return;
        }
        nb->admin_session = new_sid;
        nb->admin_at_ms = now_ms;
        nb->stat_auth_ok++;
        if (nb->ops.utc_ms != NULL)
        {
            utc_ms = nb->ops.utc_ms(nb->ops.user, &trusted);
        }
        (void)utc_ms;
        respond_reply(nb, fr->id, fr->op, req_payload, req_payload_len, "{}");
        return;
    }
    /* 校验失败（含口令配置缺失）：累计失败，5 次锁定 300 s。 */
    nb->stat_auth_fail++;
    if (nb->auth_fails < 255u)
    {
        nb->auth_fails++;
    }
    if (nb->auth_fails >= 5u)
    {
        uint8_t trusted = 0u;
        uint64_t utc_ms = 0u;
        nb->lock_until_ms = now_ms + NET_BOARD_LOCKOUT_MS;
        if (nb->ops.utc_ms != NULL)
        {
            utc_ms = nb->ops.utc_ms(nb->ops.user, &trusted);
        }
        if ((trusted != 0u) && (utc_ms > 0u))
        {
            nb->lock_until_unix = (uint32_t)(utc_ms / 1000u) + 300u;
        }
        if (nb->ops.lockout_save != NULL)
        {
            (void)nb->ops.lockout_save(nb->ops.user, nb->auth_fails, nb->lock_until_unix);
        }
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 11u);
    }
    else
    {
        if (nb->ops.lockout_save != NULL)
        {
            (void)nb->ops.lockout_save(nb->ops.user, nb->auth_fails, nb->lock_until_unix);
        }
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 8u);
    }
}

static void handle_admin(net_board_t *nb, const frame_t *fr, uint32_t now_ms,
                         const char *req_payload, uint16_t req_payload_len)
{
    net_board_admin_req_t req;
    int rc;

    if (!admin_valid(nb, now_ms))
    {
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 8u);
        return;
    }
    memset(&req, 0, sizeof(req));
    nb->next_req_id++;
    if (nb->next_req_id == 0u) { nb->next_req_id = 1u; }
    req.req_id = nb->next_req_id;

    if (strcmp(fr->op, "SETPW") == 0)
    {
        req.op = NET_BOARD_OP_PIN_SET;
        if ((fr->str_len < (uint16_t)LOCK_PIN_MIN_LEN) ||
            (fr->str_len > (uint16_t)LOCK_PIN_MAX_LEN) ||
            ((size_t)fr->str_len >= sizeof(req.pin)) ||
            (pin_valid(fr->str, (size_t)fr->str_len) == 0))
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 7u);
            return;
        }
        memcpy(req.pin, fr->str, (size_t)fr->str_len);
        req.pin[fr->str_len] = '\0';
        if (fr->nfields >= 2u)
        {
            req.user_id = (uint32_t)fr->f[1].num;
        }
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        memset(req.pin, 0, sizeof(req.pin));
        if (start_pending(nb, fr, now_ms, NET_BOARD_OP_PIN_SET, 0u, rc,
                          req_payload, req_payload_len) == 0)
        {
            /* 等待 Input 任务终态后回包（不把受理当成功）。 */
        }
        return;
    }
    if (strcmp(fr->op, "SETAPW") == 0)
    {
        uint8_t salt[16];
        uint8_t hash[32];
        uint8_t salt_len = 0u;
        uint8_t hash_len = 0u;
        uint32_t iter = 0u;
        int pr;

        if (nb->ops.password_prepare == NULL)
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 15u);
            return;
        }
        if (admin_password_valid(fr->str, (size_t)fr->str_len) == 0)
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 7u);
            return;
        }
        pr = nb->ops.password_prepare(nb->ops.user, fr->str, (size_t)fr->str_len,
                                      salt, &salt_len, hash, &hash_len, &iter);
        if (pr != 1)
        {
            memset(salt, 0, sizeof(salt));
            memset(hash, 0, sizeof(hash));
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len,
                          (pr < 0) ? 1u : 7u);
            return;
        }
        req.op = NET_BOARD_OP_PASSWORD_SET;
        memcpy(req.salt, salt, sizeof(req.salt));
        req.salt_len = salt_len;
        memcpy(req.hash, hash, sizeof(req.hash));
        req.hash_len = hash_len;
        req.iterations = iter;
        memset(salt, 0, sizeof(salt));
        memset(hash, 0, sizeof(hash));
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        memset(req.hash, 0, sizeof(req.hash));
        (void)start_pending(nb, fr, now_ms, NET_BOARD_OP_PASSWORD_SET, 0u, rc,
                            req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "CARDDEL") == 0)
    {
        req.op = NET_BOARD_OP_CARD_REVOKE;
        if (uid_hex_parse(fr->str, req.uid, &req.uid_len) != 0)
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 7u);
            return;
        }
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        (void)start_pending(nb, fr, now_ms, NET_BOARD_OP_CARD_REVOKE, 0u, rc,
                            req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "FPDEL") == 0)
    {
        req.op = NET_BOARD_OP_FP_DELETE;
        req.page = (uint16_t)fr->f[0].num;
        req.timeout_ms = NET_BOARD_ADMIN_TIMEOUT_MS;
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        /* FPDEL 成功结果为空：等真实删除终态后再回包，不把受理当成功。 */
        (void)start_pending(nb, fr, now_ms, NET_BOARD_OP_FP_DELETE, 0u, rc,
                            req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "CARDADD") == 0)
    {
        req.op = NET_BOARD_OP_CARD_ENROLL;
        req.user_id = (fr->nfields >= 1u) ? (uint32_t)fr->f[0].num : 0u;
        req.timeout_ms = NET_BOARD_ADMIN_TIMEOUT_MS;
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        /* WAIT 仅在 Input 受理（ACCEPTED）后回包；立即拒绝直接回 error，不先报 WAIT。 */
        (void)start_pending(nb, fr, now_ms, NET_BOARD_OP_CARD_ENROLL, 0u, rc,
                            req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "FPADD") == 0)
    {
        req.op = NET_BOARD_OP_FP_ENROLL;
        req.timeout_ms = NET_BOARD_ADMIN_TIMEOUT_MS;
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        (void)start_pending(nb, fr, now_ms, NET_BOARD_OP_FP_ENROLL, 0u, rc,
                            req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "UNLOCK") == 0)
    {
        /* op=7 经 01 rtos_admin_submit 由 Input 串行调用 lock_integ_admin_remote_unlock；
         * 等 FINAL 后回包，不把入队当成功；真实开锁以事件窗口 UNLOCK U 为准。 */
        req.op = NET_BOARD_OP_REMOTE_UNLOCK;
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        (void)start_pending(nb, fr, now_ms, NET_BOARD_OP_REMOTE_UNLOCK, 0u, rc,
                            req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "MODE") == 0)
    {
        /* MODE PEEK 查询/设置：经 rtos_admin op8/op9 串行执行，终态后回包。 */
        if (fr->nfields == 1u)
        {
            req.op = NET_BOARD_OP_MODE_PEEK_GET;
        }
        else
        {
            req.op = NET_BOARD_OP_MODE_PEEK_SET;
            req.flag = (fr->f[1].num != 0u) ? 1u : 0u;
        }
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        (void)start_pending(nb, fr, now_ms, req.op, 0u, rc, req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "TEMPPW") == 0)
    {
        if ((fr->nfields == 1u) && field_is(fr, 0u, "index", VAL_UINT))
        {
            req.op = NET_BOARD_OP_TEMP_GET;
            req.index = (uint8_t)fr->f[0].num;
        }
        else if (strcmp(fr->str, "ADD") == 0)
        {
            uint16_t pl = 0u;
            const char *pv = field_str(fr, 1u, &pl);
            req.op = NET_BOARD_OP_TEMP_ADD;
            if ((pv != NULL) && ((size_t)pl < sizeof(req.pin)))
            {
                memcpy(req.pin, pv, (size_t)pl);
                req.pin[pl] = '\0';
            }
            req.expire_sec = (uint32_t)fr->f[2].num;
            req.max_uses = (uint16_t)fr->f[3].num;
        }
        else if (strcmp(fr->str, "LIST") == 0)
        {
            req.op = NET_BOARD_OP_TEMP_LIST;
        }
        else if (strcmp(fr->str, "CLR") == 0)
        {
            req.op = NET_BOARD_OP_TEMP_CLR;
        }
        else /* DEL */
        {
            uint16_t rl = 0u;
            const char *rv = field_str(fr, 1u, &rl);
            req.op = NET_BOARD_OP_TEMP_DEL;
            if ((rv != NULL) && ((size_t)rl < sizeof(req.ref)))
            {
                memcpy(req.ref, rv, (size_t)rl);
                req.ref[rl] = '\0';
            }
        }
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        memset(req.pin, 0, sizeof(req.pin));
        (void)start_pending(nb, fr, now_ms, req.op, 0u, rc, req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "USER") == 0)
    {
        if ((fr->nfields == 1u) && field_is(fr, 0u, "userId", VAL_UINT))
        {
            req.op = NET_BOARD_OP_USER_GET;
            req.user_id = (uint32_t)fr->f[0].num;
        }
        else if (action_is(fr, "ADD", 3u) || action_is(fr, "RENAME", 6u))
        {
            uint16_t nl = 0u;
            const char *nv = field_str(fr, 2u, &nl);

            if ((nv == NULL) || (nl == 0u) || (nl > (uint16_t)NET_BOARD_NAME_MAX))
            {
                respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 7u);
                return;
            }
            req.op = action_is(fr, "ADD", 3u) ? NET_BOARD_OP_USER_ADD : NET_BOARD_OP_USER_RENAME;
            req.user_id = (uint32_t)fr->f[1].num;
            memcpy(req.name, nv, (size_t)nl);
            req.name[nl] = '\0';
        }
        else if (action_is(fr, "LIST", 4u))
        {
            req.op = NET_BOARD_OP_USER_LIST;
        }
        else if (action_is(fr, "NEXT", 4u))
        {
            req.op = NET_BOARD_OP_USER_NEXT;
            req.after_user_id = (fr->nfields >= 2u) ? (uint32_t)fr->f[1].num : 0u;
        }
        else if (action_is(fr, "SET_ENABLED", 11u))
        {
            req.op = NET_BOARD_OP_USER_SET_ENABLED;
            req.user_id = (uint32_t)fr->f[1].num;
            req.flag = (fr->f[2].num != 0u) ? 1u : 0u;
        }
        else /* DEL */
        {
            req.op = NET_BOARD_OP_USER_DEL;
            req.user_id = (uint32_t)fr->f[1].num;
        }
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        (void)start_pending(nb, fr, now_ms, req.op, 0u, rc, req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "CARDBIND") == 0)
    {
        req.op = NET_BOARD_OP_CARDBIND;
        if (uid_hex_parse(fr->str, req.uid, &req.uid_len) != 0)
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 7u);
            return;
        }
        req.user_id = (fr->f[1].type == VAL_NULL) ? 0u : (uint32_t)fr->f[1].num;
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        (void)start_pending(nb, fr, now_ms, req.op, 0u, rc, req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "FPBIND") == 0)
    {
        req.op = NET_BOARD_OP_FPBIND;
        req.page = (uint16_t)fr->f[0].num;
        req.user_id = (fr->f[1].type == VAL_NULL) ? 0u : (uint32_t)fr->f[1].num;
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        (void)start_pending(nb, fr, now_ms, req.op, 0u, rc, req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "PINBIND") == 0)
    {
        req.op = NET_BOARD_OP_PINBIND;
        req.user_id = (fr->f[0].type == VAL_NULL) ? 0u : (uint32_t)fr->f[0].num;
        rc = (nb->ops.admin_submit != NULL) ? nb->ops.admin_submit(nb->ops.user, &req) : -1;
        (void)start_pending(nb, fr, now_ms, req.op, 0u, rc, req_payload, req_payload_len);
        return;
    }
    respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 7u);
}

static void handle_sync(net_board_t *nb, const frame_t *fr, uint32_t now_ms,
                        const char *req_payload, uint16_t req_payload_len)
{
    uint32_t count = 0u;
    int conflict = 0;
    int rc;
    char payload[32];
    sb_t sb;

    (void)now_ms;
    if (nb->ops.sync_plan == NULL)
    {
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 1u);
        return;
    }
    rc = nb->ops.sync_plan(nb->ops.user, fr->f[0].num, &count, &conflict);
    if ((rc == 10) || (conflict != 0))
    {
        nb->synced = 0u;
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 10u);
        return;
    }
    if (rc != 0)
    {
        nb->synced = 0u;
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 7u);
        return;
    }
    sb_init(&sb, payload, sizeof(payload));
    sb_str(&sb, "{\"count\":");
    sb_u64(&sb, (uint64_t)count);
    sb_ch(&sb, '}');
    respond_reply(nb, fr->id, fr->op, req_payload, req_payload_len, payload);
    nb->synced = 0u;
    nb->replay_active = 1u;
    nb->replay_after_id = fr->f[0].num;
    nb->replay_index = 0u;
    nb->replay_remaining = count;
    if (fr->f[0].num > nb->event_cursor)
    {
        nb->event_cursor = fr->f[0].num;
    }
}

static void handle_read_op(net_board_t *nb, const frame_t *fr,
                           const char *req_payload, uint16_t req_payload_len)
{
    char payload[64];
    sb_t sb;

    sb_init(&sb, payload, sizeof(payload));
    if (strcmp(fr->op, "PWINFO") == 0)
    {
        uint32_t uid = 0u;
        if ((nb->ops.pw_info == NULL) || (nb->ops.pw_info(nb->ops.user, &uid) != 0))
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 1u);
            return;
        }
        sb_str(&sb, "{\"userId\":");
        if (uid == 0u) { sb_str(&sb, "null"); }
        else { sb_u64(&sb, (uint64_t)uid); }
        sb_ch(&sb, '}');
        respond_reply(nb, fr->id, fr->op, req_payload, req_payload_len, payload);
        return;
    }
    if (strcmp(fr->op, "CARDS") == 0)
    {
        uint16_t cnt = 0u;
        if ((nb->ops.cards_count == NULL) || (nb->ops.cards_count(nb->ops.user, &cnt) != 0))
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 1u);
            return;
        }
        sb_str(&sb, "{\"count\":");
        sb_u64(&sb, (uint64_t)cnt);
        sb_ch(&sb, '}');
        respond_reply(nb, fr->id, fr->op, req_payload, req_payload_len, payload);
        return;
    }
    if (strcmp(fr->op, "FPCNT") == 0)
    {
        uint16_t cnt = 0u;
        if ((nb->ops.fpcnt == NULL) || (nb->ops.fpcnt(nb->ops.user, &cnt) != 0))
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 1u);
            return;
        }
        sb_str(&sb, "{\"count\":");
        sb_u64(&sb, (uint64_t)cnt);
        sb_ch(&sb, '}');
        respond_reply(nb, fr->id, fr->op, req_payload, req_payload_len, payload);
        return;
    }
    respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 1u);
}

static void handle_list(net_board_t *nb, const frame_t *fr, uint32_t now_ms)
{
    lock_credential_page_t rows;
    const char *req = &nb->line_buf[fr->payload_off];
    int fp = (fr->op[0] == 'F');
    int cursor = (fr->nfields == 0u) ? -1 : (int)fr->f[0].num;
    memset(&rows, 0, sizeof(rows));
    if ((nb->ops.list == NULL) || (nb->ops.list(nb->ops.user, fp, cursor, &rows) != 0) ||
        (rows.count > (fp ? LOCK_FP_BATCH : LOCK_CARD_BATCH)))
    {
        respond_error(nb, fr->id, fr->op, req, fr->payload_len, (nb->ops.list == NULL) ? 15u : 1u);
        return;
    }
    if ((fp && (rows.count != 0u) && ((int)rows.items[0].page <= cursor)) ||
        (list_payload(nb->tx_scratch, sizeof(nb->tx_scratch), fp, &rows) != 0))
    {
        respond_error(nb, fr->id, fr->op, req, fr->payload_len, 14u);
        return;
    }
    {
        char wire[NET_BOARD_WIRE_MAX];
        size_t len;
        net_board_cache_entry_t *e;
        if ((encode_frame(nb, fr->id, "reply", fr->op, nb->tx_scratch, 0u, 0,
                          wire, sizeof(wire), &len) != 0) ||
            (out_queue(nb, (const uint8_t *)wire, len) != 0))
        {
            nb->fatal = 1u;
            return;
        }
        e = cache_alloc(nb, fr->id, fr->op, req, fr->payload_len);
        e->reply.rows = rows;
        e->wire_len = LIST_ROWS;
    }
    touch_admin(nb, now_ms);
}

static void handle_request(net_board_t *nb, const frame_t *fr, uint32_t now_ms)
{
    char *cached = nb->tx_scratch;
    size_t cached_len = 0u;
    int found = 0;
    int vr;
    const char *req_payload = &nb->line_buf[fr->payload_off];
    uint16_t req_payload_len = fr->payload_len;

    nb->stat_frames_in++;

    vr = validate_request(fr);
    if (vr < 0)
    {
        nb->stat_invalid++;
        return; /* 非法结构不执行、不续活、不回显 */
    }
    /* A cached list must not outlive administrator authorization. */
    if (((strcmp(fr->op, "CARDLIST") == 0) || (strcmp(fr->op, "FPLIST") == 0)) &&
        !admin_valid(nb, now_ms))
    {
        if (fr->id > nb->max_req_seq) { nb->max_req_seq = fr->id; }
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 8u);
        return;
    }
    if (fr->id <= nb->max_req_seq)
    {
        if (cache_find(nb, fr->id, fr->op, req_payload, req_payload_len,
                       cached, &cached_len, &found) == 0 && found != 0)
        {
            if (out_queue(nb, (const uint8_t *)cached, cached_len) != 0)
            {
                nb->fatal = 1u;
            }
        }
        else
        {
            respond_conflict(nb, fr->id, fr->op);
        }
        return;
    }
    nb->max_req_seq = fr->id;

    if (vr > 0)
    {
        unsigned code = !admin_valid(nb, now_ms) ? 8u : ((vr == 7) ? 7u : 15u);
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, code);
        return;
    }

    if ((nb->hello_done == 0u) && (strcmp(fr->op, "PING") != 0))
    {
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 6u);
        return;
    }

    if ((nb->pending_valid != 0u) && (strcmp(fr->op, "PING") != 0) &&
        (strcmp(fr->op, "STAT") != 0))
    {
        respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 1u);
        return;
    }

    if (strcmp(fr->op, "PING") == 0)
    {
        respond_reply(nb, fr->id, fr->op, req_payload, req_payload_len, "{}");
        return;
    }
    if (strcmp(fr->op, "TIME") == 0)
    {
        if (nb->ops.time_set != NULL)
        {
            (void)nb->ops.time_set(nb->ops.user, (uint32_t)fr->f[0].num);
        }
        respond_reply(nb, fr->id, fr->op, req_payload, req_payload_len, "{}");
        return;
    }
    if (strcmp(fr->op, "SYNC") == 0)
    {
        handle_sync(nb, fr, now_ms, req_payload, req_payload_len);
        return;
    }
    if (strcmp(fr->op, "STAT") == 0)
    {
        uint8_t state = 0u;
        uint16_t cards = 0u;
        uint16_t fps = 0u;
        char payload[64];
        sb_t sb;
        if ((nb->ops.stat == NULL) ||
            (nb->ops.stat(nb->ops.user, &state, &cards, &fps) != 0))
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 1u);
            return;
        }
        sb_init(&sb, payload, sizeof(payload));
        sb_str(&sb, "{\"state\":");
        sb_u64(&sb, (uint64_t)state);
        sb_str(&sb, ",\"cards\":");
        sb_u64(&sb, (uint64_t)cards);
        sb_str(&sb, ",\"fingerprints\":");
        sb_u64(&sb, (uint64_t)fps);
        sb_ch(&sb, '}');
        nb->stat_sent = 1u;
        respond_reply(nb, fr->id, fr->op, req_payload, req_payload_len, payload);
        return;
    }
    if (strcmp(fr->op, "AUTH") == 0)
    {
        handle_auth(nb, fr, now_ms, req_payload, req_payload_len);
        return;
    }
    if ((strcmp(fr->op, "PWINFO") == 0) || (strcmp(fr->op, "CARDS") == 0) ||
        (strcmp(fr->op, "FPCNT") == 0))
    {
        if (!admin_valid(nb, now_ms))
        {
            respond_error(nb, fr->id, fr->op, req_payload, req_payload_len, 8u);
            return;
        }
        handle_read_op(nb, fr, req_payload, req_payload_len);
        return;
    }
    if ((strcmp(fr->op, "CARDLIST") == 0) || (strcmp(fr->op, "FPLIST") == 0))
    {
        handle_list(nb, fr, now_ms);
        return;
    }
    handle_admin(nb, fr, now_ms, req_payload, req_payload_len);
}

static void handle_reply_or_error(net_board_t *nb, const frame_t *fr, uint32_t now_ms)
{
    if (fr->kind == FRAME_REPLY)
    {
        if ((strcmp(fr->op, "HELLO") == 0) && (fr->id == nb->hello_seq) &&
            (nb->hello_sent != 0u) && (nb->hello_done == 0u))
        {
            if ((fr->nfields == 1u) && field_is(fr, 0u, "unixSec", VAL_UINT) &&
                (fr->f[0].num <= 0xFFFFFFFFULL))
            {
                nb->hello_done = 1u;
                if (nb->ops.time_set != NULL)
                {
                    (void)nb->ops.time_set(nb->ops.user, (uint32_t)fr->f[0].num);
                }
            }
            else
            {
                nb->stat_invalid++;
            }
        }
        return;
    }
    if (fr->kind == FRAME_ERROR)
    {
        if ((strcmp(fr->op, "HELLO") == 0) && (fr->id == nb->hello_seq))
        {
            nb->fatal = 1u; /* HELLO 被拒：身份/参数不一致，立即断开 */
        }
        return;
    }
    (void)now_ms;
}

/* ---- 异步结果处理 ---- */

static const char *pending_op_name(uint8_t op)
{
    if (op == NET_BOARD_OP_PIN_SET) { return "SETPW"; }
    if (op == NET_BOARD_OP_CARD_REVOKE) { return "CARDDEL"; }
    if (op == NET_BOARD_OP_FP_DELETE) { return "FPDEL"; }
    if (op == NET_BOARD_OP_CARD_ENROLL) { return "CARDADD"; }
    if (op == NET_BOARD_OP_FP_ENROLL) { return "FPADD"; }
    if (op == NET_BOARD_OP_REMOTE_UNLOCK) { return "UNLOCK"; }
    if ((op == NET_BOARD_OP_MODE_PEEK_GET) || (op == NET_BOARD_OP_MODE_PEEK_SET)) { return "MODE"; }
    if ((op == NET_BOARD_OP_TEMP_ADD) || (op == NET_BOARD_OP_TEMP_LIST) ||
        (op == NET_BOARD_OP_TEMP_GET) || (op == NET_BOARD_OP_TEMP_DEL) ||
        (op == NET_BOARD_OP_TEMP_CLR)) { return "TEMPPW"; }
    if (op == NET_BOARD_OP_PASSWORD_SET) { return "SETAPW"; }
    if ((op >= NET_BOARD_OP_USER_ADD) && (op <= NET_BOARD_OP_USER_DEL)) { return "USER"; }
    if (op == NET_BOARD_OP_CARDBIND) { return "CARDBIND"; }
    if (op == NET_BOARD_OP_FPBIND) { return "FPBIND"; }
    if (op == NET_BOARD_OP_PINBIND) { return "PINBIND"; }
    return "";
}

/* v0.6.0 人员管理/绑定操作：设备 rc → docs/04 §5 协议码（失败绝不回成功）。 */
static unsigned map_people_rc(int32_t rc)
{
    if (rc == 0) { return 0u; }
    if (rc == -8) { return 8u; }   /* AUTH */
    if (rc == -1) { return 7u; }   /* ARG */
    if (rc == -4) { return 10u; }  /* CONFLICT（重号/停用/已用/状态冲突） */
    if (rc == -2) { return 13u; }  /* FULL（人员名额/编号历史耗尽） */
    if (rc == -3) { return 13u; }  /* NOTFOUND（人员不存在） */
    if (rc == -10) { return 4u; }  /* CARD_NF */
    if (rc == -11) { return 5u; }  /* FP_NF */
    if ((rc == -5) || (rc == -9)) { return 14u; } /* STORE / FORMAT */
    return 1u;                     /* 其他状态冲突/BUSY */
}

static void finish_pending_response(net_board_t *nb, int ok, unsigned code, uint32_t now_ms)
{
    const char *op = pending_op_name(nb->pending_op);
    char errbuf[24];
    sb_t sb;

    if (nb->pending_reply_sent != 0u)
    {
        /* CARDADD/FPADD 已回 WAIT：以同名终态事件报告结果（成功终态必须带真实 UID/页号）。 */
        if (nb->pending_op == NET_BOARD_OP_CARD_ENROLL)
        {
            if (ok != 0)
            {
                /* 成功终态必须带真实 UID；无 UID 不伪造，按失败事件报告。 */
                (void)terminal_event(nb, "CARDADD", 0, "", 2u, now_ms);
            }
            else
            {
                (void)terminal_event(nb, "CARDADD", 0, "", code, now_ms);
            }
        }
        else if (nb->pending_op == NET_BOARD_OP_FP_ENROLL)
        {
            if (ok != 0)
            {
                (void)terminal_event(nb, "FPADD", 0, "", 5u, now_ms);
            }
            else
            {
                (void)terminal_event(nb, "FPADD", 0, "", code, now_ms);
            }
        }
        if (ok != 0)
        {
            touch_admin(nb, now_ms);
        }
        else
        {
            nb->stat_admin_fail++;
        }
        if (code == 8u)
        {
            close_admin_session(nb);
        }
        return;
    }

    if (ok != 0)
    {
        touch_admin(nb, now_ms);
        nb->stat_admin_ok++;
        respond_reply(nb, (uint64_t)nb->pending_seq, op,
                      nb->pending_payload, nb->pending_payload_len, "{}");
    }
    else
    {
        nb->stat_admin_fail++;
        sb_init(&sb, errbuf, sizeof(errbuf));
        sb_str(&sb, "{\"code\":");
        sb_u64(&sb, (uint64_t)code);
        sb_ch(&sb, '}');
        respond_raw(nb, (uint64_t)nb->pending_seq, op,
                    nb->pending_payload, nb->pending_payload_len, 1, errbuf);
        if (code == 8u)
        {
            close_admin_session(nb);
        }
    }
}

static void handle_admin_result(net_board_t *nb, const net_board_admin_result_t *res,
                                uint32_t now_ms)
{
    int ok = (res->rc == 0) ? 1 : 0;
    unsigned code = 1u;
    const char *opname = pending_op_name(nb->pending_op);

    if ((nb->pending_valid == 0u) || (res->req_id != nb->pending_req_id) ||
        (res->op != nb->pending_op))
    {
        return;
    }

    /* ACCEPTED 只表示 Input 已受理异步录入（_begin 返回 0），不是终态：
     * CARDADD/FPADD 此时才回 WAIT；FPDEL/SETPW/CARDDEL/UNLOCK 等 FINAL。 */
    if (res->kind == NET_BOARD_RES_ACCEPTED)
    {
        if (((nb->pending_op == NET_BOARD_OP_CARD_ENROLL) ||
             (nb->pending_op == NET_BOARD_OP_FP_ENROLL)) &&
            (ok != 0) && (nb->pending_reply_sent == 0u))
        {
            touch_admin(nb, now_ms);
            nb->pending_reply_sent = 1u;
            respond_reply(nb, (uint64_t)nb->pending_seq, opname,
                          nb->pending_payload, nb->pending_payload_len,
                          "{\"status\":\"WAIT\"}");
        }
        return;
    }

    /* Uniform storage and timeout status, both before WAIT and in asynchronous FAIL. */
    if ((res->rc == -5) || (res->rc == -9) || (res->rc == -21))
    {
        nb->pending_valid = 0u;
        finish_pending_response(nb, 0, (res->rc == -21) ? 9u : 14u, now_ms);
        return;
    }

    /* TEMPPW / MODE 查询类成功：按 docs/04 §3 生成带数据的 reply（非空 {}）。 */
    if (ok != 0)
    {
        if (nb->pending_op == NET_BOARD_OP_MODE_PEEK_GET)
        {
            char p[24];
            sb_t q;
            sb_init(&q, p, sizeof(p));
            sb_str(&q, "{\"enabled\":");
            sb_str(&q, (res->flag != 0u) ? "true" : "false");
            sb_ch(&q, '}');
            nb->pending_valid = 0u;
            touch_admin(nb, now_ms);
            nb->stat_admin_ok++;
            respond_reply(nb, (uint64_t)nb->pending_seq, "MODE",
                          nb->pending_payload, nb->pending_payload_len, p);
            return;
        }
        if (nb->pending_op == NET_BOARD_OP_TEMP_LIST)
        {
            char p[24];
            sb_t q;
            sb_init(&q, p, sizeof(p));
            sb_str(&q, "{\"count\":");
            sb_u64(&q, (uint64_t)res->count);
            sb_ch(&q, '}');
            nb->pending_valid = 0u;
            touch_admin(nb, now_ms);
            nb->stat_admin_ok++;
            respond_reply(nb, (uint64_t)nb->pending_seq, "TEMPPW",
                          nb->pending_payload, nb->pending_payload_len, p);
            return;
        }
        if (nb->pending_op == NET_BOARD_OP_TEMP_GET)
        {
            char ref[NET_BOARD_TEMP_REF_CAP];
            char p[96];
            size_t rl;
            sb_t q;
            memcpy(ref, res->ref, sizeof(ref));
            ref[sizeof(ref) - 1u] = '\0';
            rl = strlen(ref);
            sb_init(&q, p, sizeof(p));
            sb_str(&q, "{\"ref\":");
            sb_json_str(&q, ref, rl);
            sb_str(&q, ",\"expireSec\":");
            sb_u64(&q, (uint64_t)res->expire_sec);
            sb_str(&q, ",\"maxUses\":");
            sb_u64(&q, (uint64_t)res->max_uses);
            sb_str(&q, ",\"left\":");
            sb_u64(&q, (uint64_t)res->left);
            sb_ch(&q, '}');
            nb->pending_valid = 0u;
            touch_admin(nb, now_ms);
            nb->stat_admin_ok++;
            respond_reply(nb, (uint64_t)nb->pending_seq, "TEMPPW",
                          nb->pending_payload, nb->pending_payload_len, p);
            return;
        }
        if (nb->pending_op == NET_BOARD_OP_USER_LIST)
        {
            char p[32];
            sb_t q;
            sb_init(&q, p, sizeof(p));
            sb_str(&q, "{\"value\":\"");
            sb_u64(&q, (uint64_t)res->count);
            sb_str(&q, "\"}");
            nb->pending_valid = 0u;
            touch_admin(nb, now_ms);
            nb->stat_admin_ok++;
            respond_reply(nb, (uint64_t)nb->pending_seq, "USER",
                          nb->pending_payload, nb->pending_payload_len, p);
            return;
        }
        if (nb->pending_op == NET_BOARD_OP_USER_GET)
        {
            char nm[NET_BOARD_NAME_CAP];
            char p[NET_BOARD_NAME_MAX + 24u];
            size_t nl = 0u;
            sb_t q;
            memcpy(nm, res->name, sizeof(nm));
            nm[NET_BOARD_NAME_MAX] = '\0';
            while ((nl < (size_t)NET_BOARD_NAME_MAX) && (nm[nl] != '\0')) { nl++; }
            sb_init(&q, p, sizeof(p));
            sb_str(&q, "{\"value\":");
            sb_json_str(&q, nm, nl);
            sb_ch(&q, '}');
            if (q.err != 0u)
            {
                nb->pending_valid = 0u;
                respond_error(nb, (uint64_t)nb->pending_seq, "USER",
                              nb->pending_payload, nb->pending_payload_len, 14u);
                return;
            }
            nb->pending_valid = 0u;
            touch_admin(nb, now_ms);
            nb->stat_admin_ok++;
            respond_reply(nb, (uint64_t)nb->pending_seq, "USER",
                          nb->pending_payload, nb->pending_payload_len, p);
            return;
        }
        if (nb->pending_op == NET_BOARD_OP_USER_NEXT)
        {
            char nm[NET_BOARD_NAME_CAP];
            char p[NET_BOARD_NAME_MAX + 48u];
            size_t nl = 0u;
            sb_t q;
            if (res->found == 0u)
            {
                /* 末尾：空对象结束（不携带残留字段）。 */
                nb->pending_valid = 0u;
                touch_admin(nb, now_ms);
                nb->stat_admin_ok++;
                respond_reply(nb, (uint64_t)nb->pending_seq, "USER",
                              nb->pending_payload, nb->pending_payload_len, "{}");
                return;
            }
            memcpy(nm, res->name, sizeof(nm));
            nm[NET_BOARD_NAME_MAX] = '\0';
            while ((nl < (size_t)NET_BOARD_NAME_MAX) && (nm[nl] != '\0')) { nl++; }
            sb_init(&q, p, sizeof(p));
            sb_str(&q, "{\"userId\":");
            sb_u64(&q, (uint64_t)res->user_id);
            sb_str(&q, ",\"name\":");
            sb_json_str(&q, nm, nl);
            sb_str(&q, ",\"enabled\":");
            sb_str(&q, (res->enabled != 0u) ? "true" : "false");
            sb_ch(&q, '}');
            if (q.err != 0u)
            {
                nb->pending_valid = 0u;
                respond_error(nb, (uint64_t)nb->pending_seq, "USER",
                              nb->pending_payload, nb->pending_payload_len, 14u);
                return;
            }
            nb->pending_valid = 0u;
            touch_admin(nb, now_ms);
            nb->stat_admin_ok++;
            respond_reply(nb, (uint64_t)nb->pending_seq, "USER",
                          nb->pending_payload, nb->pending_payload_len, p);
            return;
        }
    }

    if (nb->pending_op == NET_BOARD_OP_PIN_SET)
    {
        code = map_setpw_rc(res->rc);
    }
    else if (nb->pending_op == NET_BOARD_OP_CARD_REVOKE)
    {
        code = map_card_op_rc(res->rc);
    }
    else if (nb->pending_op == NET_BOARD_OP_FP_DELETE)
    {
        code = map_fp_del_rc(res->rc);
    }
    else if (nb->pending_op == NET_BOARD_OP_REMOTE_UNLOCK)
    {
        code = map_unlock_rc(res->rc);
    }
    else if ((nb->pending_op == NET_BOARD_OP_MODE_PEEK_GET) ||
             (nb->pending_op == NET_BOARD_OP_MODE_PEEK_SET))
    {
        code = map_mode_rc(res->rc);
    }
    else if ((nb->pending_op >= NET_BOARD_OP_TEMP_ADD) &&
             (nb->pending_op <= NET_BOARD_OP_TEMP_CLR))
    {
        code = map_temp_rc(res->rc);
    }
    else if ((nb->pending_op >= NET_BOARD_OP_USER_ADD) &&
             (nb->pending_op <= NET_BOARD_OP_PINBIND))
    {
        code = map_people_rc(res->rc);
    }
    else if (nb->pending_op == NET_BOARD_OP_CARD_ENROLL)
    {
        if (ok != 0)
        {
            static const char hex[] = "0123456789ABCDEF";
            char uidhex[24];
            uint8_t i;
            if (((res->uid_len != 4u) && (res->uid_len != 7u) && (res->uid_len != 10u)))
            {
                ok = 0;
                code = 2u;
            }
            else
            {
                for (i = 0u; i < res->uid_len; i++)
                {
                    uidhex[i * 2u] = hex[(res->uid[i] >> 4) & 0x0Fu];
                    uidhex[i * 2u + 1u] = hex[res->uid[i] & 0x0Fu];
                }
                uidhex[res->uid_len * 2u] = '\0';
                if (nb->pending_reply_sent == 0u)
                {
                    /* 极端情况：未收到 ACCEPTED 直接 FINAL 成功；仍先回 WAIT 再发终态事件。 */
                    nb->pending_reply_sent = 1u;
                    respond_reply(nb, (uint64_t)nb->pending_seq, "CARDADD",
                                  nb->pending_payload, nb->pending_payload_len,
                                  "{\"status\":\"WAIT\"}");
                }
                nb->pending_valid = 0u;
                touch_admin(nb, now_ms);
                nb->stat_admin_ok++;
                (void)terminal_event(nb, "CARDADD", 1, uidhex, 0u, now_ms);
                return;
            }
        }
        if (ok == 0)
        {
            code = card_terminal_code(res->rc);
        }
        nb->pending_valid = 0u;
        finish_pending_response(nb, ok, code, now_ms);
        return;
    }
    else if (nb->pending_op == NET_BOARD_OP_FP_ENROLL)
    {
        if (ok != 0)
        {
            char pagebuf[16];
            sb_t sb;
            if (res->page > 999u)
            {
                ok = 0;
                code = 5u;
            }
            else
            {
                sb_init(&sb, pagebuf, sizeof(pagebuf));
                sb_u64(&sb, (uint64_t)res->page);
                if (nb->pending_reply_sent == 0u)
                {
                    nb->pending_reply_sent = 1u;
                    respond_reply(nb, (uint64_t)nb->pending_seq, "FPADD",
                                  nb->pending_payload, nb->pending_payload_len,
                                  "{\"status\":\"WAIT\"}");
                }
                nb->pending_valid = 0u;
                touch_admin(nb, now_ms);
                nb->stat_admin_ok++;
                (void)terminal_event(nb, "FPADD", 1, pagebuf, 0u, now_ms);
                return;
            }
        }
        if (ok == 0)
        {
            code = fp_terminal_code(res->rc);
        }
        nb->pending_valid = 0u;
        finish_pending_response(nb, ok, code, now_ms);
        return;
    }
    if (nb->pending_op == NET_BOARD_OP_PASSWORD_SET)
    {
        nb->pending_valid = 0u;
        code = map_setpw_rc(res->rc);
        finish_pending_response(nb, ok, code, now_ms);
        if (ok != 0)
        {
            /* 改密成功：成功应答已入出站缓冲，随后撤销本板端会话（旧授权全部失效）。 */
            close_admin_session(nb);
        }
        return;
    }

    nb->pending_valid = 0u;
    finish_pending_response(nb, ok, code, now_ms);
}

/* ---- 对外接口 ---- */

static int valid_id_chars(const char *s, size_t max_len, int allow_dot)
{
    size_t i;
    size_t n = (s != NULL) ? strlen(s) : 0u;
    if ((n == 0u) || (n > max_len)) { return 0; }
    for (i = 0u; i < n; i++)
    {
        char c = s[i];
        int ok = ((c >= 'A') && (c <= 'Z')) || ((c >= 'a') && (c <= 'z')) ||
                 ((c >= '0') && (c <= '9')) || (c == '_') || (c == '-') ||
                 (allow_dot && (c == '.'));
        if (!ok) { return 0; }
    }
    return 1;
}

int net_board_init(net_board_t *nb, const char *device_id, const char *firmware,
                   const net_board_ops_t *ops)
{
    char fw_id[49];
    size_t flen;
    size_t slen = strlen(NET_BOARD_FW_PIN_SUFFIX);
    int add_suffix;

    if ((nb == NULL) || (ops == NULL) || (ops->write == NULL) ||
        !valid_id_chars(device_id, 48u, 0) || !valid_id_chars(firmware, 48u, 1))
    {
        return -1;
    }
    /* 在 HELLO firmware 值末尾声明长码能力后缀；已带后缀不重复追加，总长仍须 ≤48。 */
    flen = strlen(firmware);
    add_suffix = ((flen >= slen) &&
                  (strcmp(firmware + flen - slen, NET_BOARD_FW_PIN_SUFFIX) == 0)) ? 0 : 1;
    if (flen + (add_suffix ? slen : 0u) > 48u)
    {
        return -1;
    }
    memcpy(fw_id, firmware, flen);
    if (add_suffix != 0)
    {
        memcpy(&fw_id[flen], NET_BOARD_FW_PIN_SUFFIX, slen);
    }
    fw_id[flen + (add_suffix ? slen : 0u)] = '\0';
    if (!valid_id_chars(fw_id, 48u, 1))
    {
        return -1;
    }
    memset(nb, 0, sizeof(*nb));
    strncpy(nb->device_id, device_id, sizeof(nb->device_id) - 1u);
    strncpy(nb->firmware, fw_id, sizeof(nb->firmware) - 1u);
    nb->ops = *ops;
    if (nb->ops.lockout_load != NULL)
    {
        uint8_t fails = 0u;
        uint32_t until = 0u;
        if (nb->ops.lockout_load(nb->ops.user, &fails, &until) == 0)
        {
            nb->auth_fails = fails;
            nb->lock_until_unix = until;
        }
    }
    return 0;
}

int net_board_connection_up(net_board_t *nb, uint32_t now_ms)
{
    char payload[160];
    char wire[NET_BOARD_WIRE_MAX];
    size_t wlen = 0u;
    sb_t sb;

    if (nb == NULL)
    {
        return -1;
    }
    net_board_connection_down(nb);
    nb->hello_sent = 1u;
    nb->hello_done = 0u;
    nb->hello_seq = 1u;
    nb->hello_started_ms = now_ms;
    nb->max_req_seq = 0u;
    nb->event_cursor = 0u;

    sb_init(&sb, payload, sizeof(payload));
    sb_str(&sb, "{\"deviceId\":");
    sb_json_str(&sb, nb->device_id, strlen(nb->device_id));
    sb_str(&sb, ",\"firmware\":");
    sb_json_str(&sb, nb->firmware, strlen(nb->firmware));
    sb_ch(&sb, '}');
    if ((sb.err != 0u) ||
        (encode_frame(nb, nb->hello_seq, "request", "HELLO", payload, 0u, 0,
                      wire, sizeof(wire), &wlen) != 0))
    {
        nb->fatal = 1u;
        return -1;
    }
    if (out_queue(nb, (const uint8_t *)wire, wlen) != 0)
    {
        nb->fatal = 1u;
        return -1;
    }
    return 0;
}

void net_board_connection_down(net_board_t *nb)
{
    uint8_t had_pending;
    uint8_t pending_reply_sent;

    if (nb == NULL)
    {
        return;
    }
    had_pending = nb->pending_valid;
    pending_reply_sent = nb->pending_reply_sent;
    (void)pending_reply_sent;
    if (nb->admin_session != 0u)
    {
        close_admin_session(nb);
    }
    if ((had_pending != 0u) && (nb->ops.admin_cancel != NULL))
    {
        nb->ops.admin_cancel(nb->ops.user);
    }
    nb->pending_valid = 0u;
    nb->pending_reply_sent = 0u;
    nb->pending_op = 0u;
    nb->pending_seq = 0u;
    nb->pending_req_id = 0u;
    nb->pending_payload_len = 0u;
    nb->hello_sent = 0u;
    nb->hello_done = 0u;
    nb->synced = 0u;
    nb->stat_sent = 0u;
    nb->fatal = 0u;
    nb->max_req_seq = 0u;
    nb->replay_active = 0u;
    nb->replay_remaining = 0u;
    nb->replay_index = 0u;
    nb->replay_after_id = 0u;
    nb->event_cursor = 0u;
    nb->line_active = 0u;
    nb->line_discard = 0u;
    nb->line_len = 0u;
    nb->out_head = 0u;
    nb->out_tail = 0u;
    nb->out_count = 0u;
    memset(nb->cache, 0, sizeof(nb->cache));
    nb->cache_next = 0u;
}

void net_board_feed(net_board_t *nb, const uint8_t *data, size_t len, uint32_t now_ms)
{
    size_t i;
    frame_t fr;

    if ((nb == NULL) || (data == NULL) || (len == 0u) || (nb->fatal != 0u))
    {
        return;
    }
    for (i = 0u; i < len; i++)
    {
        uint8_t b = data[i];
        if (b == 0x1Eu)
        {
            if (nb->line_active != 0u)
            {
                nb->stat_dropped++;
            }
            nb->line_active = 1u;
            nb->line_discard = 0u;
            nb->line_len = 0u;
            continue;
        }
        if (nb->line_active == 0u)
        {
            continue;
        }
        if (b == 0x0Au)
        {
            if ((nb->line_discard == 0u) && (nb->line_len > 0u))
            {
                nb->line_buf[nb->line_len] = '\0';
                if (parse_record(nb->line_buf, nb->line_len, &fr) != 0)
                {
                    nb->stat_invalid++;
                }
                else if (fr.kind == FRAME_REQUEST)
                {
                    handle_request(nb, &fr, now_ms);
                }
                else
                {
                    handle_reply_or_error(nb, &fr, now_ms);
                }
            }
            nb->line_active = 0u;
            nb->line_len = 0u;
            nb->line_discard = 0u;
            continue;
        }
        if (nb->line_discard != 0u)
        {
            continue;
        }
        if ((size_t)nb->line_len >= (NET_BOARD_MAX_RECORD - 2u))
        {
            nb->line_discard = 1u;
            nb->stat_dropped++;
            continue;
        }
        nb->line_buf[nb->line_len++] = (char)b;
    }
}

static void replay_step(net_board_t *nb, uint32_t now_ms)
{
    while ((nb->replay_active != 0u) && (nb->fatal == 0u))
    {
        net_board_event_t ev;
        int rc;

        if (nb->replay_remaining == 0u)
        {
            nb->replay_active = 0u;
            nb->synced = 1u;
            break;
        }
        if (out_free(nb) < 384u)
        {
            break;
        }
        if (nb->ops.sync_next == NULL)
        {
            nb->replay_active = 0u;
            nb->synced = 0u;
            nb->fatal = 1u;
            break;
        }
        memset(&ev, 0, sizeof(ev));
        rc = nb->ops.sync_next(nb->ops.user, nb->replay_after_id, &nb->replay_index, &ev);
        if (rc != 1)
        {
            /* 回放数量与快照不一致：断开重建，避免网关等待缺失事件超时。 */
            nb->replay_active = 0u;
            nb->synced = 0u;
            nb->fatal = 1u;
            break;
        }
        if (event_encode(nb, &ev, now_ms) != 0)
        {
            nb->replay_active = 0u;
            nb->synced = 0u;
            nb->fatal = 1u;
            break;
        }
        if (ev.id > nb->event_cursor)
        {
            nb->event_cursor = ev.id;
        }
        nb->replay_remaining--;
    }
}

static void live_step(net_board_t *nb, uint32_t now_ms)
{
    while ((nb->synced != 0u) && (nb->replay_active == 0u) && (nb->fatal == 0u))
    {
        net_board_event_t ev;
        int rc;

        if ((nb->ops.live_poll == NULL) || (out_free(nb) < 384u))
        {
            break;
        }
        memset(&ev, 0, sizeof(ev));
        rc = nb->ops.live_poll(nb->ops.user, nb->event_cursor, &ev);
        if (rc != 1)
        {
            break;
        }
        if (ev.id <= nb->event_cursor)
        {
            break; /* 防止事件源返回旧号导致死循环 */
        }
        if (event_encode(nb, &ev, now_ms) != 0)
        {
            break;
        }
        nb->event_cursor = ev.id;
    }
}

void net_board_loop(net_board_t *nb, uint32_t now_ms)
{
    net_board_admin_result_t res;

    if (nb == NULL)
    {
        return;
    }
    queue_flush(nb);

    /* 首帧（HELLO 应答）8 秒超时。 */
    if ((nb->hello_sent != 0u) && (nb->hello_done == 0u) &&
        ((uint32_t)(now_ms - nb->hello_started_ms) >= NET_BOARD_HELLO_TIMEOUT_MS))
    {
        nb->fatal = 1u;
    }

    if (nb->hello_done != 0u)
    {
        /* 管理会话空闲超时。 */
        if ((nb->admin_session != 0u) &&
            ((uint32_t)(now_ms - nb->admin_at_ms) >= NET_BOARD_SESSION_MS))
        {
            close_admin_session(nb);
        }

        /* 轮询管理结果（Input 任务终态）。 */
        if ((nb->pending_valid != 0u) && (nb->ops.admin_poll != NULL))
        {
            while (nb->ops.admin_poll(nb->ops.user, &res) == 1)
            {
                if ((nb->pending_valid != 0u) && (res.req_id == nb->pending_req_id) &&
                    (res.op == nb->pending_op))
                {
                    handle_admin_result(nb, &res, now_ms);
                }
            }
        }

        /* 异步操作 30 s 超时保护（正常由 Input 任务回报终态）。 */
        if ((nb->pending_valid != 0u) &&
            ((uint32_t)(now_ms - nb->pending_started_ms) >=
             (NET_BOARD_ADMIN_TIMEOUT_MS + 5000u)))
        {
            uint8_t was_reply_sent = nb->pending_reply_sent;
            uint8_t op = nb->pending_op;
            /* 超时兜底：关闭会话（由 rtos_admin 置取消待处理，Input 任务取消），
             * 不把超时当成功，也不留下本地会话与守卫不一致。 */
            close_admin_session(nb);
            nb->pending_valid = 0u;
            if (was_reply_sent != 0u)
            {
                nb->stat_admin_fail++;
                (void)terminal_event(nb, (op == NET_BOARD_OP_CARD_ENROLL) ? "CARDADD" : "FPADD",
                                     0, "", 9u, now_ms);
            }
            else
            {
                finish_pending_response(nb, 0, 9u, now_ms);
            }
        }

        /* 会话超时若仍存在待决管理操作：取消并回报（不把受理当成功）。 */
        if ((nb->admin_session == 0u) && (nb->pending_valid != 0u))
        {
            uint8_t was_reply_sent = nb->pending_reply_sent;
            uint8_t op = nb->pending_op;
            if (nb->ops.admin_cancel != NULL)
            {
                nb->ops.admin_cancel(nb->ops.user);
            }
            nb->pending_valid = 0u;
            if (was_reply_sent != 0u)
            {
                nb->stat_admin_fail++;
                (void)terminal_event(nb, (op == NET_BOARD_OP_CARD_ENROLL) ? "CARDADD" : "FPADD",
                                     0, "", 8u, now_ms);
            }
            else
            {
                finish_pending_response(nb, 0, 8u, now_ms);
            }
        }

        replay_step(nb, now_ms);
        live_step(nb, now_ms);
    }

    queue_flush(nb);
}

int net_board_hello_done(const net_board_t *nb)
{
    return (nb != NULL) ? (int)nb->hello_done : 0;
}

int net_board_synced(const net_board_t *nb)
{
    return (nb != NULL) ? (int)nb->synced : 0;
}

int net_board_fatal(const net_board_t *nb)
{
    return (nb != NULL) ? (int)nb->fatal : 1;
}

uint32_t net_board_admin_session(const net_board_t *nb)
{
    return (nb != NULL) ? nb->admin_session : 0u;
}

void net_board_note_time(const net_board_t *nb)
{
    (void)nb;
}

#endif /* LOCK_INTEG || NET_HOST_TEST */
