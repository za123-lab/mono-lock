#include "fw_heartbeat.h"

/* ---- 编译期上界核验（ARMCC5 无 C11 _Static_assert，用负长度数组触发编译失败） ---- */
#define FW_HB_U32_DIGITS        10U  /* UINT32_MAX = 4294967295，10 位十进制 */
#define FW_HB_PREFIX_LEN        3U   /* "HB " */
#define FW_HB_SUFFIX_LEN        2U   /* "\r\n" */
#define FW_HB_FIELD_COUNT       21U
#define FW_HB_FIELD_LEN(name)   ( (uint32_t)(sizeof(name) - 1U) + 1U + FW_HB_U32_DIGITS )

/* 十进制展开缓冲按“最大位数”固定；若位数常量写错，下面断言即编译失败。 */
typedef char fw_heartbeat_u32_digits_check[
    ((sizeof("4294967295") - 1U) == FW_HB_U32_DIGITS) ? 1 : -1];

/* 最坏情况：21 个字段全部为 UINT32_MAX。字段名必须与格式化输出/静态上界保持一致。 */
#define FW_HB_WORST_CASE_LEN ( FW_HB_PREFIX_LEN \
    + FW_HB_FIELD_LEN("hal") + FW_HB_FIELD_LEN("kern") + FW_HB_FIELD_LEN("lock") \
    + FW_HB_FIELD_LEN("fw") + FW_HB_FIELD_LEN("health") + FW_HB_FIELD_LEN("qok") \
    + FW_HB_FIELD_LEN("qfail") + FW_HB_FIELD_LEN("qrecv") + FW_HB_FIELD_LEN("oacc") \
    + FW_HB_FIELD_LEN("oapp") + FW_HB_FIELD_LEN("orev") + FW_HB_FIELD_LEN("odup") \
    + FW_HB_FIELD_LEN("uwake") + FW_HB_FIELD_LEN("utmo") + FW_HB_FIELD_LEN("isrrx") \
    + FW_HB_FIELD_LEN("isrtx") + FW_HB_FIELD_LEN("hbok") + FW_HB_FIELD_LEN("hbdone") \
    + FW_HB_FIELD_LEN("hbskip") + FW_HB_FIELD_LEN("hbfail") + FW_HB_FIELD_LEN("latmax") \
    + ( FW_HB_FIELD_COUNT - 1U ) /* 字段之间的空格 */ \
    + FW_HB_SUFFIX_LEN )

typedef char fw_heartbeat_line_max_check[
    ( FW_HEARTBEAT_LINE_MAX >= ( FW_HB_WORST_CASE_LEN + 1U ) ) ? 1 : -1];

/* 追加一个字符：始终返回“逻辑长度”；只有为结尾 NUL 留出空间时才真正写入。 */
static size_t hb_append_char(char *buf, size_t cap, size_t pos, char c)
{
    if ((buf != NULL) && ((pos + 1U) < cap))
    {
        buf[pos] = c;
    }
    return pos + 1U;
}

static size_t hb_append_str(char *buf, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        pos = hb_append_char(buf, cap, pos, *s);
        s++;
    }
    return pos;
}

/* 无符号十进制，自实现以避免 snprintf/stdio（microlib 下不引入格式化库）。 */
static size_t hb_append_u32(char *buf, size_t cap, size_t pos, uint32_t value)
{
    char digits[FW_HB_U32_DIGITS];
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
        pos = hb_append_char(buf, cap, pos, digits[n]);
    }
    return pos;
}

#define FW_HB_APPEND_FIELD(field) \
    do \
    { \
        pos = hb_append_char(buf, cap, pos, ' '); \
        pos = hb_append_str(buf, cap, pos, #field "="); \
        pos = hb_append_u32(buf, cap, pos, s->field); \
    } while (0)

size_t fw_heartbeat_format(char *buf, size_t cap, const fw_heartbeat_snapshot_t *s)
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

    pos = hb_append_str(buf, cap, pos, "HB");
    FW_HB_APPEND_FIELD(hal);
    FW_HB_APPEND_FIELD(kern);
    FW_HB_APPEND_FIELD(lock);
    FW_HB_APPEND_FIELD(fw);
    FW_HB_APPEND_FIELD(health);
    FW_HB_APPEND_FIELD(qok);
    FW_HB_APPEND_FIELD(qfail);
    FW_HB_APPEND_FIELD(qrecv);
    FW_HB_APPEND_FIELD(oacc);
    FW_HB_APPEND_FIELD(oapp);
    FW_HB_APPEND_FIELD(orev);
    FW_HB_APPEND_FIELD(odup);
    FW_HB_APPEND_FIELD(uwake);
    FW_HB_APPEND_FIELD(utmo);
    FW_HB_APPEND_FIELD(isrrx);
    FW_HB_APPEND_FIELD(isrtx);
    FW_HB_APPEND_FIELD(hbok);
    FW_HB_APPEND_FIELD(hbdone);
    FW_HB_APPEND_FIELD(hbskip);
    FW_HB_APPEND_FIELD(hbfail);
    FW_HB_APPEND_FIELD(latmax);
    pos = hb_append_str(buf, cap, pos, "\r\n");

    if ((buf != NULL) && (cap > 0U))
    {
        /* 未截断：NUL 在 pos；截断：NUL 在 cap-1，二者都不越过 cap。 */
        buf[(pos < cap) ? pos : (cap - 1U)] = '\0';
    }

    return pos;
}
