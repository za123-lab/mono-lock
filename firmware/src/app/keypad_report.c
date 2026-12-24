/*
 * M2 键盘验证报告行格式化实现（纯 C）。格式说明见 keypad_report.h。
 */
#include "keypad_report.h"

#define KP_U32_DIGITS 10U
#define KP_U8_DIGITS 3U

/* 编译期上界核验（ARMCC5 无 C11 _Static_assert，用负长度数组触发编译失败）。 */
#define KP_FIELD_LEN(name, vdigits) ( 1U + (uint32_t)(sizeof(name) - 1U) + 1U + (uint32_t)(vdigits) )
#define KP_WORST_CASE_LEN ( 1U /* "K" */ \
    + KP_FIELD_LEN("raw", 4U) \
    + KP_FIELD_LEN("held", 2U) \
    + KP_FIELD_LEN("ev", 2U) \
    + KP_FIELD_LEN("key", 2U) \
    + KP_FIELD_LEN("mode", KP_U8_DIGITS) \
    + KP_FIELD_LEN("len", KP_U8_DIGITS) \
    + KP_FIELD_LEN("n", KP_U32_DIGITS) \
    + 2U /* "\r\n" */ \
    + 1U /* NUL */ )

typedef char keypad_report_line_max_check[
    (KEYPAD_REPORT_LINE_MAX >= KP_WORST_CASE_LEN) ? 1 : -1];

static size_t kp_append_char(char *buf, size_t cap, size_t pos, char c)
{
    if ((buf != NULL) && ((pos + 1U) < cap))
    {
        buf[pos] = c;
    }
    return pos + 1U;
}

static size_t kp_append_u32(char *buf, size_t cap, size_t pos, uint32_t value)
{
    char digits[KP_U32_DIGITS];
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
        pos = kp_append_char(buf, cap, pos, digits[n]);
    }
    return pos;
}

static size_t kp_append_hex(char *buf, size_t cap, size_t pos, uint32_t value, uint32_t digits)
{
    static const char hex[16] = "0123456789ABCDEF";
    uint32_t i;

    for (i = 0U; i < digits; i++)
    {
        uint32_t shift = (digits - 1U - i) * 4U;
        pos = kp_append_char(buf, cap, pos, hex[(value >> shift) & 0x0FU]);
    }
    return pos;
}

size_t keypad_report_format(char *buf, size_t cap, const keypad_report_t *s)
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

    pos = kp_append_char(buf, cap, pos, 'K');
    pos = kp_append_char(buf, cap, pos, ' ');
    pos = kp_append_char(buf, cap, pos, 'r');
    pos = kp_append_char(buf, cap, pos, 'a');
    pos = kp_append_char(buf, cap, pos, 'w');
    pos = kp_append_char(buf, cap, pos, '=');
    pos = kp_append_hex(buf, cap, pos, (uint32_t)s->raw, 4U);

    pos = kp_append_char(buf, cap, pos, ' ');
    pos = kp_append_char(buf, cap, pos, 'h');
    pos = kp_append_char(buf, cap, pos, 'e');
    pos = kp_append_char(buf, cap, pos, 'l');
    pos = kp_append_char(buf, cap, pos, 'd');
    pos = kp_append_char(buf, cap, pos, '=');
    pos = kp_append_hex(buf, cap, pos, (uint32_t)s->held, 2U);

    pos = kp_append_char(buf, cap, pos, ' ');
    pos = kp_append_char(buf, cap, pos, 'e');
    pos = kp_append_char(buf, cap, pos, 'v');
    pos = kp_append_char(buf, cap, pos, '=');
    pos = kp_append_hex(buf, cap, pos, (uint32_t)s->ev, 2U);

    pos = kp_append_char(buf, cap, pos, ' ');
    pos = kp_append_char(buf, cap, pos, 'k');
    pos = kp_append_char(buf, cap, pos, 'e');
    pos = kp_append_char(buf, cap, pos, 'y');
    pos = kp_append_char(buf, cap, pos, '=');
    pos = kp_append_hex(buf, cap, pos, (uint32_t)s->key, 2U);

    pos = kp_append_char(buf, cap, pos, ' ');
    pos = kp_append_char(buf, cap, pos, 'm');
    pos = kp_append_char(buf, cap, pos, 'o');
    pos = kp_append_char(buf, cap, pos, 'd');
    pos = kp_append_char(buf, cap, pos, 'e');
    pos = kp_append_char(buf, cap, pos, '=');
    pos = kp_append_u32(buf, cap, pos, (uint32_t)s->mode);

    pos = kp_append_char(buf, cap, pos, ' ');
    pos = kp_append_char(buf, cap, pos, 'l');
    pos = kp_append_char(buf, cap, pos, 'e');
    pos = kp_append_char(buf, cap, pos, 'n');
    pos = kp_append_char(buf, cap, pos, '=');
    pos = kp_append_u32(buf, cap, pos, (uint32_t)s->len);

    pos = kp_append_char(buf, cap, pos, ' ');
    pos = kp_append_char(buf, cap, pos, 'n');
    pos = kp_append_char(buf, cap, pos, '=');
    pos = kp_append_u32(buf, cap, pos, s->n);

    pos = kp_append_char(buf, cap, pos, '\r');
    pos = kp_append_char(buf, cap, pos, '\n');

    if ((buf != NULL) && (cap > 0U))
    {
        if (pos < cap)
        {
            buf[pos] = '\0';
        }
        else
        {
            buf[cap - 1U] = '\0';
        }
    }

    return pos;
}
