/*
 * M2 RGB 验证报告行格式化实现（纯 C）。格式说明见 rgb_report.h。
 */
#include "rgb_report.h"

#define RP_U32_DIGITS 10U

#define RP_FIELD_LEN(name, vdigits) ( 1U + (uint32_t)(sizeof(name) - 1U) + 1U + (uint32_t)(vdigits) )
#define RP_WORST_CASE_LEN ( 3U /* "RGB" */ \
    + RP_FIELD_LEN("r", 1U) \
    + RP_FIELD_LEN("g", 1U) \
    + RP_FIELD_LEN("b", 1U) \
    + RP_FIELD_LEN("n", RP_U32_DIGITS) \
    + 2U /* "\r\n" */ \
    + 1U /* NUL */ )

typedef char rgb_report_line_max_check[
    (RGB_REPORT_LINE_MAX >= RP_WORST_CASE_LEN) ? 1 : -1];

static size_t rp_append_char(char *buf, size_t cap, size_t pos, char c)
{
    if ((buf != NULL) && ((pos + 1U) < cap))
    {
        buf[pos] = c;
    }
    return pos + 1U;
}

static size_t rp_append_str(char *buf, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        pos = rp_append_char(buf, cap, pos, *s);
        s++;
    }
    return pos;
}

static size_t rp_append_u32(char *buf, size_t cap, size_t pos, uint32_t value)
{
    char digits[RP_U32_DIGITS];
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
        pos = rp_append_char(buf, cap, pos, digits[n]);
    }
    return pos;
}

#define RP_APPEND_SPACE_NAME(name) \
    do \
    { \
        pos = rp_append_char(buf, cap, pos, ' '); \
        pos = rp_append_str(buf, cap, pos, #name "="); \
    } while (0)

size_t rgb_report_format(char *buf, size_t cap, const rgb_report_t *s)
{
    size_t pos = 0U;

    if (s == NULL)
    {
        if ((buf != NULL) && (cap > 0U))
        {
            buf[0] = '\0';
        }
        return 0U;
    }

    pos = rp_append_str(buf, cap, pos, "RGB");
    RP_APPEND_SPACE_NAME(r);
    pos = rp_append_u32(buf, cap, pos, (uint32_t)s->r);
    RP_APPEND_SPACE_NAME(g);
    pos = rp_append_u32(buf, cap, pos, (uint32_t)s->g);
    RP_APPEND_SPACE_NAME(b);
    pos = rp_append_u32(buf, cap, pos, (uint32_t)s->b);
    RP_APPEND_SPACE_NAME(n);
    pos = rp_append_u32(buf, cap, pos, s->n);
    pos = rp_append_str(buf, cap, pos, "\r\n");

    if ((buf != NULL) && (cap > 0U))
    {
        buf[(pos < cap) ? pos : (cap - 1U)] = '\0';
    }
    return pos;
}
