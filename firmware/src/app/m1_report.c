/*
 * M1 自检报告行格式化（纯 C，不依赖 HAL/RTOS/stdio）。
 * 用法：M1 自检构建（-ExtraDefines M1_SELFTEST）下由 Input 任务每 5 s 组装一行经
 * USART1 心跳发送通道输出；主机测试见 firmware/test/host/test_m1_report.c。
 */
#include "m1_report.h"

#define M1_U32_DIGITS 10U /* UINT32_MAX = 4294967295 */
#define M1_I32_DIGITS 11U /* INT32_MIN = -2147483648 */

/* 编译期上界核验（ARMCC5 无 C11 _Static_assert，用负长度数组触发编译失败）。 */
/* 单个字段最坏长度：前导空格 + 字段名 + '=' + 数值位数。 */
#define M1_FIELD_LEN(name, vdigits) ( 1U + (uint32_t)(sizeof(name) - 1U) + 1U + (uint32_t)(vdigits) )
#define M1_WORST_CASE_LEN ( 2U /* "M1" */ \
    + M1_FIELD_LEN("eep", M1_I32_DIGITS) \
    + M1_FIELD_LEN("jedec", 6U) \
    + M1_FIELD_LEN("jrc", M1_I32_DIGITS) \
    + M1_FIELD_LEN("lse", M1_I32_DIGITS) \
    + M1_FIELD_LEN("first", M1_U32_DIGITS) \
    + M1_FIELD_LEN("rtc", M1_I32_DIGITS) \
    + M1_FIELD_LEN("sec", M1_U32_DIGITS) \
    + M1_FIELD_LEN("tick", M1_U32_DIGITS) \
    + M1_FIELD_LEN("n", M1_U32_DIGITS) \
    + 2U /* "\r\n" */ \
    + 1U /* NUL */ )

typedef char m1_report_line_max_check[
    (M1_REPORT_LINE_MAX >= M1_WORST_CASE_LEN) ? 1 : -1];

static size_t m1_append_char(char *buf, size_t cap, size_t pos, char c)
{
    if ((buf != NULL) && ((pos + 1U) < cap))
    {
        buf[pos] = c;
    }
    return pos + 1U;
}

static size_t m1_append_str(char *buf, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        pos = m1_append_char(buf, cap, pos, *s);
        s++;
    }
    return pos;
}

static size_t m1_append_u32(char *buf, size_t cap, size_t pos, uint32_t value)
{
    char digits[M1_U32_DIGITS];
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
        pos = m1_append_char(buf, cap, pos, digits[n]);
    }
    return pos;
}

static size_t m1_append_i32(char *buf, size_t cap, size_t pos, int32_t value)
{
    uint32_t mag;

    if (value < 0)
    {
        pos = m1_append_char(buf, cap, pos, '-');
        /* 先 +1 再取负，避免 INT32_MIN 取负溢出。 */
        mag = (uint32_t)(-(value + 1)) + 1U;
    }
    else
    {
        mag = (uint32_t)value;
    }
    return m1_append_u32(buf, cap, pos, mag);
}

static size_t m1_append_hex6(char *buf, size_t cap, size_t pos, uint32_t value)
{
    static const char hex[16] = "0123456789ABCDEF";
    int shift;

    for (shift = 20; shift >= 0; shift -= 4)
    {
        pos = m1_append_char(buf, cap, pos, hex[(value >> (uint32_t)shift) & 0x0FU]);
    }
    return pos;
}

#define M1_APPEND_SPACE_NAME(name) \
    do \
    { \
        pos = m1_append_char(buf, cap, pos, ' '); \
        pos = m1_append_str(buf, cap, pos, #name "="); \
    } while (0)

size_t m1_report_format(char *buf, size_t cap, const m1_report_t *s)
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

    pos = m1_append_str(buf, cap, pos, "M1");
    M1_APPEND_SPACE_NAME(eep);
    pos = m1_append_i32(buf, cap, pos, s->eep);
    M1_APPEND_SPACE_NAME(jedec);
    pos = m1_append_hex6(buf, cap, pos, s->jedec);
    M1_APPEND_SPACE_NAME(jrc);
    pos = m1_append_i32(buf, cap, pos, s->jrc);
    M1_APPEND_SPACE_NAME(lse);
    pos = m1_append_i32(buf, cap, pos, s->lse);
    M1_APPEND_SPACE_NAME(first);
    pos = m1_append_u32(buf, cap, pos, s->first);
    M1_APPEND_SPACE_NAME(rtc);
    pos = m1_append_i32(buf, cap, pos, s->rtc);
    M1_APPEND_SPACE_NAME(sec);
    pos = m1_append_u32(buf, cap, pos, s->sec);
    M1_APPEND_SPACE_NAME(tick);
    pos = m1_append_u32(buf, cap, pos, s->tick);
    M1_APPEND_SPACE_NAME(n);
    pos = m1_append_u32(buf, cap, pos, s->n);
    pos = m1_append_str(buf, cap, pos, "\r\n");

    if ((buf != NULL) && (cap > 0U))
    {
        buf[(pos < cap) ? pos : (cap - 1U)] = '\0';
    }
    return pos;
}
