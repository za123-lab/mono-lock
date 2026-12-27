#if defined(LOCK_INTEG) || defined(LOCK_PIN_POLICY_HOST_TEST)
/*
 * Agent 03：临时密码与虚位密码策略实现（纯 C）。接口与流程见 lock_pin_policy.h。
 * 本文件不访问硬件、不使用动态内存、不输出日志，也不保存/回显明文密码。
 */
#include <stddef.h>
#include <string.h>
#include "lock_pin_policy.h"
#include "lock_deadline.h"

static void lpp_zero(void *ptr, size_t len)
{
    uint8_t *b = (uint8_t *)ptr;
    size_t i;

    for (i = 0u; i < len; i++)
    {
        b[i] = 0u;
    }
}

static int lpp_clock_valid(const lock_pin_clock_t *clock)
{
    return ((clock != NULL) && (clock->trusted != 0u) && (clock->unix_sec != 0u)) ? 1 : 0;
}

static int lpp_digits_valid(const uint8_t *digits, uint8_t len)
{
    uint8_t i;

    if ((digits == NULL) || (len == 0u) || (len > (uint8_t)LOCK_PIN_POLICY_INPUT_MAX))
    {
        return 0;
    }
    for (i = 0u; i < len; i++)
    {
        if (digits[i] > 9u)
        {
            return 0;
        }
    }
    return 1;
}

static int lpp_pin_len_valid(const uint8_t *digits, uint8_t len)
{
    return ((len >= (uint8_t)LOCK_PIN_MIN_LEN) && (len <= (uint8_t)LOCK_PIN_MAX_LEN) &&
            (lpp_digits_valid(digits, len) != 0)) ? 1 : 0;
}

static int lpp_ref_valid(const char *ref)
{
    static const char hex[] = "0123456789abcdef";
    uint8_t i;
    uint8_t j;

    if ((ref == NULL) || (ref[0] != 't'))
    {
        return 0;
    }
    /* 先逐字节确认长度足够，避免对短字符串越界读取。 */
    for (i = 0u; i < 16u; i++)
    {
        if (ref[1u + i] == '\0')
        {
            return 0;
        }
    }
    if (ref[LOCK_PIN_POLICY_REF_CHARS] != '\0')
    {
        return 0;
    }
    for (i = 0u; i < 16u; i++)
    {
        int ok = 0;

        for (j = 0u; j < 16u; j++)
        {
            if (ref[1u + i] == hex[j])
            {
                ok = 1;
                break;
            }
        }
        if (ok == 0)
        {
            return 0;
        }
    }
    return 1;
}

static int lpp_ref_equal(const char *a, const char *b)
{
    uint8_t i;

    if ((a == NULL) || (b == NULL))
    {
        return 0;
    }
    for (i = 0u; i <= (uint8_t)LOCK_PIN_POLICY_REF_CHARS; i++)
    {
        if (a[i] != b[i])
        {
            return 0;
        }
    }
    return 1;
}

static void lpp_copy_ref(char *dst, const char *src)
{
    uint8_t i;

    for (i = 0u; i <= (uint8_t)LOCK_PIN_POLICY_REF_CHARS; i++)
    {
        dst[i] = src[i];
    }
}

static void lpp_clear_record(lock_pin_temp_record_t *rec)
{
    if (rec != NULL)
    {
        lpp_zero(rec, sizeof(*rec));
    }
}

static void lpp_copy_record(lock_pin_temp_record_t *dst,
                            const lock_pin_temp_record_t *src)
{
    lpp_clear_record(dst);
    lpp_copy_ref(dst->ref, src->ref);
    dst->expire_sec = src->expire_sec;
    dst->max_uses = src->max_uses;
    dst->left = src->left;
    dst->pin_len = src->pin_len;
    dst->verifier = src->verifier;
}

int lock_pin_policy_snapshot_validate(const lock_pin_policy_snapshot_t *snap)
{
    uint8_t i;
    uint8_t j;

    if (snap == NULL)
    {
        return 0;
    }
    if ((snap->peek_enabled > 1u) ||
        (snap->count > (uint8_t)LOCK_PIN_POLICY_TEMP_MAX))
    {
        return 0;
    }
    for (i = 0u; i < snap->count; i++)
    {
        const lock_pin_temp_record_t *rec = &snap->items[i];

        if (lpp_ref_valid(rec->ref) == 0)
        {
            return 0;
        }
        if (rec->expire_sec == 0u)
        {
            return 0;
        }
        if ((rec->pin_len < (uint8_t)LOCK_PIN_MIN_LEN) ||
            (rec->pin_len > (uint8_t)LOCK_PIN_MAX_LEN))
        {
            return 0;
        }
        if (rec->max_uses == 0u)
        {
            /* 不限次：left 必须为 0，0 表示不限而不是耗尽。 */
            if (rec->left != 0u)
            {
                return 0;
            }
        }
        else
        {
            /* 有限次：有效项必有 1..max_uses；left==0 的耗尽项必须已删除。 */
            if ((rec->left == 0u) || (rec->left > rec->max_uses))
            {
                return 0;
            }
        }
        for (j = 0u; j < i; j++)
        {
            if (lpp_ref_equal(snap->items[j].ref, rec->ref) != 0)
            {
                return 0;
            }
        }
    }
    return 1;
}

static int lpp_emit_char(char *buf, uint32_t cap, uint32_t *pos, char c)
{
    if (*pos >= cap)
    {
        return 0;
    }
    buf[*pos] = c;
    (*pos)++;
    return 1;
}

static int lpp_emit_text(char *buf, uint32_t cap, uint32_t *pos,
                         const char *text)
{
    while (*text != '\0')
    {
        if (lpp_emit_char(buf, cap, pos, *text) == 0)
        {
            return 0;
        }
        text++;
    }
    return 1;
}

static int lpp_emit_u32(char *buf, uint32_t cap, uint32_t *pos, uint32_t v)
{
    char tmp[10];
    uint8_t n = 0u;

    do
    {
        tmp[n] = (char)('0' + (char)(v % 10u));
        n++;
        v /= 10u;
    } while (v != 0u);
    while (n > 0u)
    {
        n--;
        if (lpp_emit_char(buf, cap, pos, tmp[n]) == 0)
        {
            return 0;
        }
    }
    return 1;
}

static int lpp_emit_hex_bytes(char *buf, uint32_t cap, uint32_t *pos,
                              const uint8_t *bytes, uint8_t len)
{
    static const char hex[] = "0123456789abcdef";
    uint8_t i;

    for (i = 0u; i < len; i++)
    {
        if ((lpp_emit_char(buf, cap, pos, hex[(bytes[i] >> 4) & 0x0Fu]) == 0) ||
            (lpp_emit_char(buf, cap, pos, hex[bytes[i] & 0x0Fu]) == 0))
        {
            return 0;
        }
    }
    return 1;
}

int lock_pin_policy_snapshot_encode(const lock_pin_policy_snapshot_t *snap,
                                    char *buf, uint32_t cap, uint32_t *out_len)
{
    uint32_t pos = 0u;
    uint8_t i;

    if ((snap == NULL) || (buf == NULL) || (cap == 0u))
    {
        return 0;
    }
    buf[0] = '\0';
    if (lock_pin_policy_snapshot_validate(snap) == 0)
    {
        return 0;
    }
    if ((lpp_emit_text(buf, cap, &pos, "LP2\nK ") == 0) ||
        (lpp_emit_char(buf, cap, &pos, (char)('0' + snap->peek_enabled)) == 0) ||
        (lpp_emit_text(buf, cap, &pos, "\nN ") == 0) ||
        (lpp_emit_u32(buf, cap, &pos, (uint32_t)snap->count) == 0) ||
        (lpp_emit_char(buf, cap, &pos, '\n') == 0))
    {
        return 0;
    }
    for (i = 0u; i < snap->count; i++)
    {
        const lock_pin_temp_record_t *rec = &snap->items[i];

        if ((lpp_emit_text(buf, cap, &pos, "R ") == 0) ||
            (lpp_emit_text(buf, cap, &pos, rec->ref) == 0) ||
            (lpp_emit_char(buf, cap, &pos, ' ') == 0) ||
            (lpp_emit_u32(buf, cap, &pos, rec->expire_sec) == 0) ||
            (lpp_emit_char(buf, cap, &pos, ' ') == 0) ||
            (lpp_emit_u32(buf, cap, &pos, (uint32_t)rec->max_uses) == 0) ||
            (lpp_emit_char(buf, cap, &pos, ' ') == 0) ||
            (lpp_emit_u32(buf, cap, &pos, (uint32_t)rec->left) == 0) ||
            (lpp_emit_char(buf, cap, &pos, ' ') == 0) ||
            (lpp_emit_u32(buf, cap, &pos, (uint32_t)rec->pin_len) == 0) ||
            (lpp_emit_char(buf, cap, &pos, ' ') == 0) ||
            (lpp_emit_hex_bytes(buf, cap, &pos, rec->verifier.bytes,
                                (uint8_t)LOCK_PIN_POLICY_VERIFIER_BYTES) == 0) ||
            (lpp_emit_char(buf, cap, &pos, '\n') == 0))
        {
            return 0;
        }
    }
    if (pos >= cap)
    {
        return 0; /* 需保留结尾 NUL */
    }
    buf[pos] = '\0';
    if (out_len != NULL)
    {
        *out_len = pos;
    }
    return 1;
}

/* 读一行到 line（去可选行尾 CR）；返回 1=读到、0=EOF、-1=超长/含 NUL。 */
static int lpp_next_line(const char **cursor, const char *end,
                         char *line, uint32_t cap)
{
    const char *s = *cursor;
    const char *e;
    uint32_t n = 0u;

    if (s >= end)
    {
        return 0;
    }
    e = s;
    while ((e < end) && (*e != '\n'))
    {
        if (*e == '\0')
        {
            return -1;
        }
        e++;
    }
    *cursor = (e < end) ? (e + 1) : e;
    while (s < e)
    {
        if ((n + 1u) >= cap)
        {
            return -1;
        }
        line[n] = *s;
        n++;
        s++;
    }
    if ((n > 0u) && (line[n - 1u] == '\r'))
    {
        n--;
    }
    line[n] = '\0';
    return 1;
}

static uint8_t lpp_split_fields(char *line, char *fields[], uint8_t max_fields)
{
    uint8_t n = 0u;
    char *p = line;

    if ((line == NULL) || (*p == '\0'))
    {
        return 0u;
    }
    for (;;)
    {
        if (n >= max_fields)
        {
            return 0u;
        }
        fields[n] = p;
        n++;
        while ((*p != '\0') && (*p != ' '))
        {
            p++;
        }
        if (*p == '\0')
        {
            return n;
        }
        *p = '\0';
        p++;
        if (*p == '\0')
        {
            return 0u; /* 行尾多空格 */
        }
    }
}

static int lpp_dec_u32(const char *s, uint32_t *out)
{
    uint32_t v = 0u;
    uint8_t digits = 0u;

    if ((s == NULL) || (*s == '\0'))
    {
        return 0;
    }
    if ((s[0] == '0') && (s[1] != '\0'))
    {
        return 0; /* 禁止前导零（"0" 除外） */
    }
    while (*s != '\0')
    {
        uint32_t d;

        if ((*s < '0') || (*s > '9'))
        {
            return 0;
        }
        d = (uint32_t)(*s - '0');
        if (v > (0xFFFFFFFFu / 10u))
        {
            return 0;
        }
        v *= 10u;
        if (v > (0xFFFFFFFFu - d))
        {
            return 0;
        }
        v += d;
        digits++;
        if (digits > 10u)
        {
            return 0;
        }
        s++;
    }
    *out = v;
    return 1;
}

static int lpp_hex_nibble(char c)
{
    if ((c >= '0') && (c <= '9'))
    {
        return (int)(c - '0');
    }
    if ((c >= 'a') && (c <= 'f'))
    {
        return (int)(c - 'a') + 10;
    }
    if ((c >= 'A') && (c <= 'F'))
    {
        return (int)(c - 'A') + 10;
    }
    return -1;
}

static int lpp_parse_hex_bytes(const char *s, uint8_t *out, uint8_t len)
{
    uint8_t i;

    for (i = 0u; i < len; i++)
    {
        int hi = lpp_hex_nibble(s[2u * (uint8_t)i]);
        int lo = lpp_hex_nibble(s[(2u * (uint8_t)i) + 1u]);

        if ((hi < 0) || (lo < 0))
        {
            return 0;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (s[2u * len] == '\0') ? 1 : 0;
}

int lock_pin_policy_snapshot_decode(lock_pin_policy_snapshot_t *out,
                                    const char *buf, uint32_t len)
{
    lock_pin_policy_snapshot_t tmp;
    const char *cursor;
    const char *end;
    char line[192];
    char *fields[8];
    uint8_t nf;
    uint8_t i;
    uint32_t v;
    int rc;
    int legacy = 0;

    if ((out == NULL) || (buf == NULL) || (len == 0u))
    {
        return 0;
    }
    lpp_zero(&tmp, sizeof(tmp));
    cursor = buf;
    end = buf + len;

    rc = lpp_next_line(&cursor, end, line, (uint32_t)sizeof(line));
    if (rc != 1)
    {
        return 0;
    }
    if (strcmp(line, "LP1") == 0)
    {
        legacy = 1;
    }
    else if (strcmp(line, "LP2") != 0)
    {
        return 0;
    }

    rc = lpp_next_line(&cursor, end, line, (uint32_t)sizeof(line));
    if (rc != 1)
    {
        return 0;
    }
    nf = lpp_split_fields(line, fields, 8u);
    if ((nf != 2u) || (strcmp(fields[0], "K") != 0) ||
        (lpp_dec_u32(fields[1], &v) == 0) || (v > 1u))
    {
        return 0;
    }
    tmp.peek_enabled = (uint8_t)v;

    rc = lpp_next_line(&cursor, end, line, (uint32_t)sizeof(line));
    if (rc != 1)
    {
        return 0;
    }
    nf = lpp_split_fields(line, fields, 8u);
    if ((nf != 2u) || (strcmp(fields[0], "N") != 0) ||
        (lpp_dec_u32(fields[1], &v) == 0) ||
        (v > (uint32_t)LOCK_PIN_POLICY_TEMP_MAX))
    {
        return 0;
    }
    tmp.count = (uint8_t)v;

    for (i = 0u; i < tmp.count; i++)
    {
        lock_pin_temp_record_t *rec = &tmp.items[i];

        rc = lpp_next_line(&cursor, end, line, (uint32_t)sizeof(line));
        if (rc != 1)
        {
            return 0;
        }
        nf = lpp_split_fields(line, fields, 8u);
        if ((nf != (legacy ? 6u : 7u)) || (strcmp(fields[0], "R") != 0) ||
            (lpp_ref_valid(fields[1]) == 0))
        {
            return 0;
        }
        lpp_copy_ref(rec->ref, fields[1]);
        if ((lpp_dec_u32(fields[2], &rec->expire_sec) == 0) ||
            (rec->expire_sec == 0u) ||
            (lpp_dec_u32(fields[3], &v) == 0) || (v > 255u))
        {
            return 0;
        }
        rec->max_uses = (uint8_t)v;
        if ((lpp_dec_u32(fields[4], &v) == 0) || (v > 255u))
        {
            return 0;
        }
        rec->left = (uint8_t)v;
        if (legacy != 0)
        {
            rec->pin_len = (uint8_t)LOCK_PIN_DEFAULT_LEN;
        }
        else
        {
            if ((lpp_dec_u32(fields[5], &v) == 0) ||
                (v < (uint32_t)LOCK_PIN_MIN_LEN) || (v > (uint32_t)LOCK_PIN_MAX_LEN))
            {
                return 0;
            }
            rec->pin_len = (uint8_t)v;
        }
        if (lpp_parse_hex_bytes(legacy ? fields[5] : fields[6], rec->verifier.bytes,
                                (uint8_t)LOCK_PIN_POLICY_VERIFIER_BYTES) == 0)
        {
            return 0;
        }
    }

    rc = lpp_next_line(&cursor, end, line, (uint32_t)sizeof(line));
    if (rc != 0)
    {
        return 0; /* 多条/空行/损坏均拒绝 */
    }
    if (lock_pin_policy_snapshot_validate(&tmp) == 0)
    {
        return 0;
    }
    *out = tmp;
    return 1;
}

static int lpp_ref_exists(const lock_pin_policy_t *p, const char *ref)
{
    uint8_t i;

    for (i = 0u; i < p->count; i++)
    {
        if (lpp_ref_equal(p->items[i].ref, ref) != 0)
        {
            return 1;
        }
    }
    return 0;
}

static int lpp_find_ref(const lock_pin_policy_t *p, const char *ref)
{
    uint8_t i;

    for (i = 0u; i < p->count; i++)
    {
        if (lpp_ref_equal(p->items[i].ref, ref) != 0)
        {
            return (int)i;
        }
    }
    return -1;
}

static void lpp_fill_view(const lock_pin_temp_record_t *rec,
                          lock_pin_temp_view_t *out)
{
    if ((rec == NULL) || (out == NULL))
    {
        return;
    }
    lpp_zero(out, sizeof(*out));
    lpp_copy_ref(out->ref, rec->ref);
    out->expire_sec = rec->expire_sec;
    out->max_uses = rec->max_uses;
    out->left = (rec->max_uses == 0u) ? 0u : rec->left;
}

static int lpp_verify_digits(const lock_pin_policy_t *p,
                             const lock_pin_verifier_t *verifier,
                             const uint8_t *digits, uint8_t len)
{
    if ((p == NULL) || (verifier == NULL) || (p->verifier.verify == NULL) ||
        (digits == NULL))
    {
        return 0;
    }
    return (p->verifier.verify(p->verifier.ctx, verifier, digits, len) != 0) ? 1 : 0;
}

static int lpp_normal_matches(const lock_pin_policy_t *p,
                              const lock_pin_verifier_t *normal_verifier,
                              const uint8_t *digits, uint8_t len,
                              uint8_t normal_len)
{
    if ((normal_verifier == NULL) || (normal_len < (uint8_t)LOCK_PIN_MIN_LEN) ||
        (normal_len > (uint8_t)LOCK_PIN_MAX_LEN) || (len != normal_len))
    {
        return 0;
    }
    return lpp_verify_digits(p, normal_verifier, digits, len);
}

static int lpp_peek_matches(const lock_pin_policy_t *p,
                            const lock_pin_verifier_t *normal_verifier,
                            const uint8_t *digits, uint8_t len, uint8_t normal_len)
{
    uint8_t start;

    if ((p == NULL) || (normal_verifier == NULL) ||
        (p->verifier.verify == NULL) || (digits == NULL))
    {
        return 0;
    }
    if ((normal_len < (uint8_t)LOCK_PIN_MIN_LEN) ||
        (normal_len > (uint8_t)LOCK_PIN_MAX_LEN))
    {
        return 0;
    }
    if ((len <= normal_len) || (len > (uint8_t)LOCK_PIN_POLICY_INPUT_MAX))
    {
        return 0;
    }
    for (start = 0u; start <= (uint8_t)(len - normal_len); start++)
    {
        if (lpp_normal_matches(p, normal_verifier, &digits[start], normal_len, normal_len) != 0)
        {
            return 1;
        }
    }
    return 0;
}

void lock_pin_policy_init(lock_pin_policy_t *p, int peek_default)
{
    if (p == NULL)
    {
        return;
    }
    lpp_zero(p, sizeof(*p));
    p->peek_enabled = (peek_default != 0) ? 1u : 0u; /* 调用方传 0 为默认关闭 */
}

void lock_pin_policy_bind_ifaces(lock_pin_policy_t *p,
                                 const lock_pin_verifier_if_t *verifier,
                                 const lock_pin_random_if_t *random)
{
    if (p == NULL)
    {
        return;
    }
    lpp_zero(&p->verifier, sizeof(p->verifier));
    lpp_zero(&p->random, sizeof(p->random));
    if (verifier != NULL)
    {
        p->verifier = *verifier;
    }
    if (random != NULL)
    {
        p->random = *random;
    }
}

int lock_pin_policy_export(const lock_pin_policy_t *p,
                           const lock_pin_auth_result_t *pending,
                           lock_pin_policy_snapshot_t *out)
{
    uint8_t i;
    uint8_t w = 0u;
    int applied = (pending == NULL) ? 1 : 0;

    if ((p == NULL) || (out == NULL))
    {
        return 0;
    }
    if ((pending != NULL) && (pending->decision != LOCK_PIN_AUTH_TEMP_FINITE))
    {
        return 0;
    }
    lpp_zero(out, sizeof(*out));
    out->peek_enabled = (p->peek_enabled != 0u) ? 1u : 0u;

    for (i = 0u; i < p->count; i++)
    {
        const lock_pin_temp_record_t *rec = &p->items[i];
        lock_pin_temp_record_t exported;

        if ((rec->max_uses != 0u) && (rec->left == 0u))
        {
            continue; /* 已用完的有限项不属于有效项 */
        }
        lpp_copy_record(&exported, rec);

        if (pending != NULL)
        {
            if ((lpp_ref_valid(pending->ref) != 0) &&
                (lpp_ref_equal(pending->ref, rec->ref) != 0))
            {
                if ((pending->left_before == 0u) ||
                    (rec->max_uses == 0u) ||
                    (pending->left_before != rec->left) ||
                    (pending->left_after != (uint8_t)(pending->left_before - 1u)))
                {
                    lpp_zero(out, sizeof(*out));
                    return 0;
                }
                applied = 1;
                if (pending->left_after == 0u)
                {
                    continue; /* 保存后即耗尽，快照中移除 */
                }
                exported.left = pending->left_after;
            }
        }
        if (w >= (uint8_t)LOCK_PIN_POLICY_TEMP_MAX)
        {
            lpp_zero(out, sizeof(*out));
            return 0;
        }
        lpp_copy_record(&out->items[w], &exported);
        w++;
    }
    if (applied == 0)
    {
        lpp_zero(out, sizeof(*out));
        return 0;
    }
    out->count = w;
    if (lock_pin_policy_snapshot_validate(out) == 0)
    {
        lpp_zero(out, sizeof(*out));
        return 0;
    }
    return 1;
}

int lock_pin_policy_import(lock_pin_policy_t *p,
                           const lock_pin_policy_snapshot_t *snap)
{
    uint8_t i;

    if ((p == NULL) || (snap == NULL))
    {
        return 0;
    }
    /* 先全量校验，全部通过后再替换，避免失败留下半截状态。 */
    if (lock_pin_policy_snapshot_validate(snap) == 0)
    {
        return 0;
    }

    p->peek_enabled = snap->peek_enabled;
    p->count = snap->count;
    for (i = 0u; i < (uint8_t)LOCK_PIN_POLICY_TEMP_MAX; i++)
    {
        if (i < snap->count)
        {
            lpp_copy_record(&p->items[i], &snap->items[i]);
        }
        else
        {
            lpp_clear_record(&p->items[i]);
        }
    }
    return 1;
}

int lock_pin_policy_set_peek(lock_pin_policy_t *p, int enabled)
{
    if (p == NULL)
    {
        return -1; /* 数值对齐 lock_iface LOCK_IFACE_ERR_ARG */
    }
    p->peek_enabled = (enabled != 0) ? 1u : 0u;
    return 0; /* 数值对齐 lock_iface LOCK_IFACE_OK */
}

int lock_pin_policy_get_peek(const lock_pin_policy_t *p)
{
    return ((p != NULL) && (p->peek_enabled != 0u)) ? 1 : 0;
}

int lock_pin_policy_peek(const lock_pin_policy_t *p)
{
    return lock_pin_policy_get_peek(p);
}

uint8_t lock_pin_policy_prune(lock_pin_policy_t *p, const lock_pin_clock_t *clock)
{
    uint8_t r;
    uint8_t w = 0u;
    uint8_t old_count;
    uint8_t removed = 0u;
    int clock_ok;

    if (p == NULL)
    {
        return 0u;
    }
    clock_ok = lpp_clock_valid(clock);
    old_count = p->count;

    for (r = 0u; r < old_count; r++)
    {
        const lock_pin_temp_record_t *rec = &p->items[r];
        int dead = 0;

        if ((rec->max_uses != 0u) && (rec->left == 0u))
        {
            dead = 1;
        }
        if ((clock_ok != 0) && (clock->unix_sec >= rec->expire_sec))
        {
            dead = 1;
        }
        if (dead != 0)
        {
            removed++;
            continue;
        }
        if (w != r)
        {
            lpp_copy_record(&p->items[w], rec);
        }
        w++;
    }
    for (r = w; r < old_count; r++)
    {
        lpp_clear_record(&p->items[r]);
    }
    p->count = w;
    return removed;
}

uint8_t lock_pin_policy_count(const lock_pin_policy_t *p)
{
    return (p != NULL) ? p->count : 0u;
}

int lock_pin_policy_get(const lock_pin_policy_t *p, uint8_t index,
                        lock_pin_temp_view_t *out)
{
    if ((p == NULL) || (out == NULL) || (index >= p->count))
    {
        return 0;
    }
    lpp_fill_view(&p->items[index], out);
    return 1;
}

lock_pin_temp_status_t lock_pin_policy_temp_add(
    lock_pin_policy_t *p,
    const uint8_t *pin_digits, uint8_t pin_len,
    uint32_t expire_sec, uint16_t max_uses,
    const lock_pin_clock_t *clock,
    const lock_pin_verifier_t *normal_verifier, uint8_t normal_len,
    lock_pin_temp_view_t *created)
{
    uint8_t i;
    uint8_t attempt;
    uint8_t rnd[8];
    uint8_t start;
    static const char hex[] = "0123456789abcdef";
    char new_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    int found_ref = 0;
    lock_pin_verifier_t verifier;

    if (p == NULL)
    {
        return LOCK_PIN_TEMP_ERR_PARAM;
    }
    if ((lpp_pin_len_valid(pin_digits, pin_len) == 0) || (max_uses > 255u))
    {
        return LOCK_PIN_TEMP_ERR_PARAM;
    }
    if (lpp_clock_valid(clock) == 0)
    {
        return LOCK_PIN_TEMP_ERR_TIME;
    }
    if ((expire_sec == 0u) || (expire_sec <= clock->unix_sec))
    {
        return LOCK_PIN_TEMP_ERR_EXPIRED;
    }
    if ((p->verifier.generate == NULL) || (p->verifier.verify == NULL))
    {
        return LOCK_PIN_TEMP_ERR_VERIFIER;
    }
    if (p->random.fill == NULL)
    {
        return LOCK_PIN_TEMP_ERR_RANDOM;
    }
    if (normal_verifier == NULL)
    {
        return LOCK_PIN_TEMP_ERR_VERIFIER; /* 必须校验与普通码重复 */
    }

    (void)lock_pin_policy_prune(p, clock);
    if (p->count >= (uint8_t)LOCK_PIN_POLICY_TEMP_MAX)
    {
        return LOCK_PIN_TEMP_ERR_FULL;
    }

    /* 与普通码同值或包含完整普通码：无论防窥开关如何都拒绝（协议 10）。 */
    if ((normal_verifier != NULL) &&
        (normal_len >= (uint8_t)LOCK_PIN_MIN_LEN) &&
        (normal_len <= (uint8_t)LOCK_PIN_MAX_LEN) &&
        (pin_len >= normal_len))
    {
        for (start = 0u; start <= (uint8_t)(pin_len - normal_len); start++)
        {
            if (lpp_normal_matches(p, normal_verifier, &pin_digits[start],
                                   normal_len, normal_len) != 0)
            {
                return LOCK_PIN_TEMP_ERR_DUPLICATE_NORMAL;
            }
        }
    }
    for (i = 0u; i < p->count; i++)
    {
        if ((p->items[i].pin_len == pin_len) &&
            (lpp_verify_digits(p, &p->items[i].verifier, pin_digits,
                               pin_len) != 0))
        {
            return LOCK_PIN_TEMP_ERR_DUPLICATE_TEMP;
        }
    }

    lpp_zero(&verifier, sizeof(verifier));
    if (p->verifier.generate(p->verifier.ctx, pin_digits,
                             pin_len, &verifier) == 0)
    {
        return LOCK_PIN_TEMP_ERR_VERIFIER;
    }

    for (attempt = 0u; attempt < 8u; attempt++)
    {
        lpp_zero(rnd, sizeof(rnd));
        if (p->random.fill(p->random.ctx, rnd, 8u) == 0)
        {
            return LOCK_PIN_TEMP_ERR_RANDOM;
        }
        new_ref[0] = 't';
        for (i = 0u; i < 8u; i++)
        {
            new_ref[1u + (i * 2u)] = hex[(rnd[i] >> 4) & 0x0Fu];
            new_ref[2u + (i * 2u)] = hex[rnd[i] & 0x0Fu];
        }
        new_ref[LOCK_PIN_POLICY_REF_CHARS] = '\0';
        if (lpp_ref_exists(p, new_ref) == 0)
        {
            found_ref = 1;
            break;
        }
    }
    if (found_ref == 0)
    {
        return LOCK_PIN_TEMP_ERR_RANDOM;
    }

    lpp_clear_record(&p->items[p->count]);
    lpp_copy_ref(p->items[p->count].ref, new_ref);
    p->items[p->count].expire_sec = expire_sec;
    p->items[p->count].max_uses = (uint8_t)max_uses;
    p->items[p->count].left = (max_uses == 0u) ? 0u : (uint8_t)max_uses;
    p->items[p->count].pin_len = pin_len;
    p->items[p->count].verifier = verifier;
    if (created != NULL)
    {
        lpp_fill_view(&p->items[p->count], created);
    }
    p->count++;
    return LOCK_PIN_TEMP_OK;
}

lock_pin_temp_status_t lock_pin_policy_temp_del(lock_pin_policy_t *p,
                                                const char *ref)
{
    int idx;
    uint8_t i;

    if (p == NULL)
    {
        return LOCK_PIN_TEMP_ERR_PARAM;
    }
    if (lpp_ref_valid(ref) == 0)
    {
        return LOCK_PIN_TEMP_ERR_PARAM;
    }
    idx = lpp_find_ref(p, ref);
    if (idx < 0)
    {
        return LOCK_PIN_TEMP_ERR_NOT_FOUND;
    }
    for (i = (uint8_t)idx; (i + 1u) < p->count; i++)
    {
        lpp_copy_record(&p->items[i], &p->items[i + 1u]);
    }
    p->count--;
    lpp_clear_record(&p->items[p->count]);
    return LOCK_PIN_TEMP_OK;
}

void lock_pin_policy_temp_clear(lock_pin_policy_t *p)
{
    uint8_t i;

    if (p == NULL)
    {
        return;
    }
    for (i = 0u; i < p->count; i++)
    {
        lpp_clear_record(&p->items[i]);
    }
    p->count = 0u;
}

lock_pin_auth_decision_t lock_pin_policy_authorize(
    lock_pin_policy_t *p,
    const uint8_t *digits, uint8_t len,
    const lock_pin_verifier_t *normal_verifier, uint8_t normal_len,
    const lock_pin_clock_t *clock,
    const lock_auth_t *auth,
    uint32_t now_ms,
    lock_pin_auth_result_t *out)
{
    uint8_t i;
    int clock_ok;
    int normal_len_ok;
    int temp_recognized = 0;
    int saw_expired = 0;
    int saw_exhausted = 0;
    uint8_t auth_state = (uint8_t)LOCK_AUTH_STATE_IDLE;
    int auth_active = 0;

    if (out == NULL)
    {
        return LOCK_PIN_AUTH_DENIED;
    }
    lpp_zero(out, sizeof(*out));
    out->decision = LOCK_PIN_AUTH_DENIED;
    out->deny_reason = LOCK_PIN_DENY_BAD_INPUT;

    if (p == NULL)
    {
        return out->decision;
    }

    /* 1) 先检查本地锁定与开锁窗口，再匹配密码。 */
    if (auth != NULL)
    {
        auth_state = auth->state;
        if ((auth_state == (uint8_t)LOCK_AUTH_STATE_LOCKOUT) ||
            (auth_state == (uint8_t)LOCK_AUTH_STATE_UNLOCKED))
        {
            if (lock_deadline_expired(now_ms, auth->deadline_ms) == 0)
            {
                auth_active = 1;
            }
        }
    }
    if (auth_active != 0)
    {
        if (auth_state == (uint8_t)LOCK_AUTH_STATE_LOCKOUT)
        {
            out->decision = LOCK_PIN_AUTH_IGNORED_LOCKED;
            out->deny_reason = LOCK_PIN_DENY_NONE;
            return out->decision;
        }
        if (auth_state == (uint8_t)LOCK_AUTH_STATE_UNLOCKED)
        {
            out->decision = LOCK_PIN_AUTH_IGNORED_UNLOCKED;
            out->deny_reason = LOCK_PIN_DENY_NONE;
            return out->decision;
        }
    }

    /* 2) 输入格式：1..16 位数字；超长整串拒绝，不截断。 */
    if (lpp_digits_valid(digits, len) == 0)
    {
        out->decision = LOCK_PIN_AUTH_DENIED;
        out->deny_reason = LOCK_PIN_DENY_BAD_INPUT;
        return out->decision;
    }

    clock_ok = lpp_clock_valid(clock);
    if (p->verifier.verify == NULL)
    {
        out->decision = LOCK_PIN_AUTH_DENIED;
        out->deny_reason = LOCK_PIN_DENY_VERIFIER;
        return out->decision;
    }

    normal_len_ok = ((normal_verifier != NULL) &&
                     (normal_len >= (uint8_t)LOCK_PIN_MIN_LEN) &&
                     (normal_len <= (uint8_t)LOCK_PIN_MAX_LEN)) ? 1 : 0;

    /* 3a) 普通码精确匹配：按已存普通码真实长度，不依赖临时码时钟。 */
    if ((normal_len_ok != 0) &&
        (lpp_normal_matches(p, normal_verifier, digits, len, normal_len) != 0))
    {
        out->decision = LOCK_PIN_AUTH_NORMAL;
        out->deny_reason = LOCK_PIN_DENY_NONE;
        return out->decision;
    }

    /* 3b) 临时码精确匹配：每条按自身实际长度完整比对，绝不做子串匹配。
     *     已识别（校验值命中）但时钟失信/到期/耗尽的临时码直接拒绝，不回退到防窥。 */
    for (i = 0u; i < p->count; i++)
    {
        const lock_pin_temp_record_t *rec = &p->items[i];

        if (len != rec->pin_len)
        {
            continue;
        }
        if (lpp_verify_digits(p, &rec->verifier, digits, len) == 0)
        {
            continue;
        }
        temp_recognized = 1;
        if (clock_ok == 0)
        {
            saw_expired = 0;
            saw_exhausted = 0;
            continue; /* 已识别但时钟不可信：直接拒绝（下方统一返回） */
        }
        if (clock->unix_sec >= rec->expire_sec)
        {
            saw_expired = 1;
            continue;
        }
        if ((rec->max_uses != 0u) && (rec->left == 0u))
        {
            saw_exhausted = 1;
            continue;
        }
        lpp_copy_ref(out->ref, rec->ref);
        if (rec->max_uses == 0u)
        {
            out->decision = LOCK_PIN_AUTH_TEMP_UNLIMITED;
            out->deny_reason = LOCK_PIN_DENY_NONE;
            out->left_before = 0u;
            out->left_after = 0u;
            return out->decision;
        }
        out->decision = LOCK_PIN_AUTH_TEMP_FINITE;
        out->deny_reason = LOCK_PIN_DENY_NONE;
        out->left_before = rec->left;
        out->left_after = (uint8_t)(rec->left - 1u);
        return out->decision;
    }

    if (temp_recognized != 0)
    {
        out->decision = LOCK_PIN_AUTH_DENIED;
        if (clock_ok == 0)
        {
            out->deny_reason = LOCK_PIN_DENY_TEMP_TIME_UNTRUSTED;
        }
        else if (saw_expired != 0)
        {
            out->deny_reason = LOCK_PIN_DENY_TEMP_EXPIRED;
        }
        else if (saw_exhausted != 0)
        {
            out->deny_reason = LOCK_PIN_DENY_TEMP_EXHAUSTED;
        }
        else
        {
            out->deny_reason = LOCK_PIN_DENY_NO_MATCH;
        }
        return out->decision;
    }

    /* 4) 防窥：仅当开启、输入长于普通码真实长度且总长不超过 16 时，
     *    按已存普通码真实长度查连续窗口；临时码永不参与窗口匹配。 */
    if ((normal_len_ok != 0) && (len > normal_len) &&
        (len <= (uint8_t)LOCK_PIN_POLICY_INPUT_MAX))
    {
        if (p->peek_enabled == 0u)
        {
            out->decision = LOCK_PIN_AUTH_DENIED;
            out->deny_reason = LOCK_PIN_DENY_PEEK_DISABLED;
            return out->decision;
        }
        if (lpp_peek_matches(p, normal_verifier, digits, len, normal_len) != 0)
        {
            out->decision = LOCK_PIN_AUTH_NORMAL;
            out->deny_reason = LOCK_PIN_DENY_NONE;
            out->peek_used = 1u;
            return out->decision;
        }
        out->decision = LOCK_PIN_AUTH_DENIED;
        out->deny_reason = LOCK_PIN_DENY_NO_MATCH;
        return out->decision;
    }

    /* 5) 其余（短于普通码长度、未配置普通码或无法形成合法窗口）：不匹配。 */
    out->decision = LOCK_PIN_AUTH_DENIED;
    out->deny_reason = LOCK_PIN_DENY_NO_MATCH;
    return out->decision;
}

int lock_pin_policy_confirm_use(lock_pin_policy_t *p,
                                const lock_pin_auth_result_t *pending)
{
    int idx;
    uint8_t i;
    lock_pin_temp_record_t *rec;

    if ((p == NULL) || (pending == NULL))
    {
        return 0;
    }
    if ((pending->decision != LOCK_PIN_AUTH_TEMP_FINITE) ||
        (lpp_ref_valid(pending->ref) == 0) ||
        (pending->left_before == 0u) ||
        (pending->left_after != (uint8_t)(pending->left_before - 1u)))
    {
        return 0;
    }
    idx = lpp_find_ref(p, pending->ref);
    if (idx < 0)
    {
        return 0;
    }
    rec = &p->items[idx];
    if ((rec->max_uses == 0u) || (rec->left != pending->left_before))
    {
        return 0; /* 已被其他操作改变，禁止二次扣减/授权 */
    }
    if (pending->left_after == 0u)
    {
        for (i = (uint8_t)idx; (i + 1u) < p->count; i++)
        {
            lpp_copy_record(&p->items[i], &p->items[i + 1u]);
        }
        p->count--;
        lpp_clear_record(&p->items[p->count]);
    }
    else
    {
        rec->left = pending->left_after;
    }
    return 1;
}
#endif /* LOCK_INTEG || LOCK_PIN_POLICY_HOST_TEST */
