/*
 * M2 霍尔验证报告行格式化实现（纯 C）。格式说明见 hall_report.h。
 */
#include "hall_report.h"

#define HP_U32_DIGITS 10U /* UINT32_MAX = 4294967295 */

/* 编译期上界核验（ARMCC5 无 C11 _Static_assert，用负长度数组触发编译失败）。 */
/* 单个字段最坏长度：前导空格 + 字段名 + '=' + 数值位数。 */
#define HP_FIELD_LEN(name, vdigits) ( 1U + (uint32_t)(sizeof(name) - 1U) + 1U + (uint32_t)(vdigits) )
#define HP_WORST_CASE_LEN ( 1U /* "H" */ \
    + HP_FIELD_LEN("raw", 1U) \
    + HP_FIELD_LEN("near", 1U) \
    + HP_FIELD_LEN("state", 1U) \
    + HP_FIELD_LEN("age", HP_U32_DIGITS) \
    + HP_FIELD_LEN("ev", 1U) \
    + HP_FIELD_LEN("n", HP_U32_DIGITS) \
    + 2U /* "\r\n" */ \
    + 1U /* NUL */ )

typedef char hall_report_line_max_check[
    (HALL_REPORT_LINE_MAX >= HP_WORST_CASE_LEN) ? 1 : -1];

static size_t hp_append_char(char *buf, size_t cap, size_t pos, char c)
{
    if ((buf != NULL) && ((pos + 1U) < cap))
    {
        buf[pos] = c;
    }
    return pos + 1U;
}

static size_t hp_append_str(char *buf, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        pos = hp_append_char(buf, cap, pos, *s);
        s++;
    }
    return pos;
}

static size_t hp_append_u32(char *buf, size_t cap, size_t pos, uint32_t value)
{
    char digits[HP_U32_DIGITS];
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
        pos = hp_append_char(buf, cap, pos, digits[n]);
    }
    return pos;
}

#define HP_APPEND_SPACE_NAME(name) \
    do \
    { \
        pos = hp_append_char(buf, cap, pos, ' '); \
        pos = hp_append_str(buf, cap, pos, #name "="); \
    } while (0)

size_t hall_report_format(char *buf, size_t cap, const hall_report_t *s)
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

    pos = hp_append_char(buf, cap, pos, 'H');
    HP_APPEND_SPACE_NAME(raw);
    pos = hp_append_u32(buf, cap, pos, (uint32_t)s->raw);
    HP_APPEND_SPACE_NAME(near);
    pos = hp_append_u32(buf, cap, pos, (uint32_t)s->near);
    HP_APPEND_SPACE_NAME(state);
    pos = hp_append_u32(buf, cap, pos, (uint32_t)s->state);
    HP_APPEND_SPACE_NAME(age);
    pos = hp_append_u32(buf, cap, pos, s->age);
    HP_APPEND_SPACE_NAME(ev);
    pos = hp_append_u32(buf, cap, pos, (uint32_t)s->ev);
    HP_APPEND_SPACE_NAME(n);
    pos = hp_append_u32(buf, cap, pos, s->n);
    pos = hp_append_str(buf, cap, pos, "\r\n");

    if ((buf != NULL) && (cap > 0U))
    {
        buf[(pos < cap) ? pos : (cap - 1U)] = '\0';
    }
    return pos;
}
