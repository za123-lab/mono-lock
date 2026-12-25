/*
 * RFID 验证报告行格式化实现（纯 C）。格式说明见 rfid_report.h。
 */
#include "rfid_report.h"

#define RR_U32_DIGITS 10U

/* 最坏长度核验：ver/age/n 各 10 位 u32；uid 最多 20 hex；len/ev/present 各 1 位。 */
#define RR_FIELD_LEN(name, vdigits) ( 1U + (uint32_t)(sizeof(name) - 1U) + 1U + (uint32_t)(vdigits) )
#define RR_WORST_CASE_LEN ( 1U /* "R" */ \
    + RR_FIELD_LEN("ver", RR_U32_DIGITS) \
    + RR_FIELD_LEN("present", 1U) \
    + RR_FIELD_LEN("uid", 20U) \
    + RR_FIELD_LEN("len", 2U) \
    + RR_FIELD_LEN("ev", 1U) \
    + RR_FIELD_LEN("age", RR_U32_DIGITS) \
    + RR_FIELD_LEN("n", RR_U32_DIGITS) \
    + 2U /* "\r\n" */ \
    + 1U /* NUL */ )

typedef char rfid_report_line_max_check[
    (RFID_REPORT_LINE_MAX >= RR_WORST_CASE_LEN) ? 1 : -1];

static size_t rr_append_char(char *buf, size_t cap, size_t pos, char c)
{
    if ((buf != NULL) && ((pos + 1U) < cap))
    {
        buf[pos] = c;
    }
    return pos + 1U;
}

static size_t rr_append_str(char *buf, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        pos = rr_append_char(buf, cap, pos, *s);
        s++;
    }
    return pos;
}

static size_t rr_append_u32(char *buf, size_t cap, size_t pos, uint32_t value)
{
    char digits[RR_U32_DIGITS];
    size_t n = 0U;

    if (value == 0U)
    {
        digits[n] = '0';
        n++;
    }
    else
    {
        while (value > 0U)
        {
            digits[n] = (char)('0' + (char)(value % 10U));
            n++;
            value /= 10U;
        }
    }
    while (n > 0U)
    {
        n--;
        pos = rr_append_char(buf, cap, pos, digits[n]);
    }
    return pos;
}

static size_t rr_append_hexbyte(char *buf, size_t cap, size_t pos, uint8_t b)
{
    static const char hex[] = "0123456789ABCDEF";
    pos = rr_append_char(buf, cap, pos, hex[(b >> 4) & 0x0Fu]);
    pos = rr_append_char(buf, cap, pos, hex[b & 0x0Fu]);
    return pos;
}

#define RR_APPEND_SPACE_NAME(name) \
    do \
    { \
        pos = rr_append_char(buf, cap, pos, ' '); \
        pos = rr_append_str(buf, cap, pos, #name "="); \
    } while (0)

size_t rfid_report_format(char *buf, size_t cap, const rfid_report_t *s)
{
    size_t pos = 0U;
    uint8_t i;
    uint8_t ulen;

    if (s == NULL)
    {
        if ((buf != NULL) && (cap > 0U))
        {
            buf[0] = '\0';
        }
        return 0U;
    }

    ulen = (s->uid_len <= 10u) ? s->uid_len : 10u;

    pos = rr_append_char(buf, cap, pos, 'R');
    RR_APPEND_SPACE_NAME(ver);
    pos = rr_append_u32(buf, cap, pos, s->ver);
    RR_APPEND_SPACE_NAME(present);
    pos = rr_append_u32(buf, cap, pos, (uint32_t)((s->present != 0u) ? 1U : 0U));
    RR_APPEND_SPACE_NAME(uid);
    if ((ulen == 0u) || (s->present == 0u))
    {
        pos = rr_append_char(buf, cap, pos, '-');
    }
    else
    {
        for (i = 0U; i < ulen; i++)
        {
            pos = rr_append_hexbyte(buf, cap, pos, s->uid[i]);
        }
    }
    RR_APPEND_SPACE_NAME(len);
    pos = rr_append_u32(buf, cap, pos, (uint32_t)ulen);
    RR_APPEND_SPACE_NAME(ev);
    pos = rr_append_u32(buf, cap, pos, (uint32_t)s->ev);
    RR_APPEND_SPACE_NAME(age);
    pos = rr_append_u32(buf, cap, pos, s->age);
    RR_APPEND_SPACE_NAME(n);
    pos = rr_append_u32(buf, cap, pos, s->n);
    pos = rr_append_str(buf, cap, pos, "\r\n");

    if ((buf != NULL) && (cap > 0U))
    {
        buf[(pos < cap) ? pos : (cap - 1U)] = '\0';
    }
    return pos;
}
