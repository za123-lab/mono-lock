/*
 * test_fw_heartbeat.c — fw_heartbeat 纯 C 格式化器主机测试（gcc）。
 * 覆盖：精确整行/字段顺序、全 0、全 UINT32_MAX、混合值、cap=0/1/required-2/-1/required/+1/更大、
 *       s==NULL、buf==NULL、金丝雀（前后越界）、单行 CRLF、最坏长度上界与 FW_HEARTBEAT_LINE_MAX。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "fw_heartbeat.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do \
    { \
        g_checks++; \
        if (!(cond)) \
        { \
            g_failures++; \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

#define CANARY 0xA5U
#define CANARY_OFF 8U
#define BUF_SIZE (FW_HEARTBEAT_LINE_MAX + 32U)

static const char kAllZero[] =
    "HB hal=0 kern=0 lock=0 fw=0 health=0 qok=0 qfail=0 qrecv=0 oacc=0 oapp=0 orev=0 odup=0 "
    "uwake=0 utmo=0 isrrx=0 isrtx=0 hbok=0 hbdone=0 hbskip=0 hbfail=0 latmax=0\r\n";

static const char kAllMax[] =
    "HB hal=4294967295 kern=4294967295 lock=4294967295 fw=4294967295 health=4294967295 "
    "qok=4294967295 qfail=4294967295 qrecv=4294967295 oacc=4294967295 oapp=4294967295 "
    "orev=4294967295 odup=4294967295 uwake=4294967295 utmo=4294967295 isrrx=4294967295 "
    "isrtx=4294967295 hbok=4294967295 hbdone=4294967295 hbskip=4294967295 hbfail=4294967295 "
    "latmax=4294967295\r\n";

static const char kDistinct[] =
    "HB hal=1 kern=2 lock=3 fw=4 health=5 qok=6 qfail=7 qrecv=8 oacc=9 oapp=10 orev=11 odup=12 "
    "uwake=13 utmo=14 isrrx=15 isrtx=16 hbok=17 hbdone=18 hbskip=19 hbfail=20 latmax=21\r\n";

static const char kMixed[] =
    "HB hal=1001 kern=1002 lock=7 fw=42 health=12 qok=100 qfail=1 qrecv=99 oacc=30 oapp=29 "
    "orev=2 odup=1 uwake=10 utmo=29 isrrx=2 isrtx=10 hbok=10 hbdone=9 hbskip=1 hbfail=0 "
    "latmax=3\r\n";

static void fill_all(fw_heartbeat_snapshot_t *s, uint32_t v)
{
    s->hal = v;
    s->kern = v;
    s->lock = v;
    s->fw = v;
    s->health = v;
    s->qok = v;
    s->qfail = v;
    s->qrecv = v;
    s->oacc = v;
    s->oapp = v;
    s->orev = v;
    s->odup = v;
    s->uwake = v;
    s->utmo = v;
    s->isrrx = v;
    s->isrtx = v;
    s->hbok = v;
    s->hbdone = v;
    s->hbskip = v;
    s->hbfail = v;
    s->latmax = v;
}

static void fill_distinct(fw_heartbeat_snapshot_t *s)
{
    s->hal = 1U;
    s->kern = 2U;
    s->lock = 3U;
    s->fw = 4U;
    s->health = 5U;
    s->qok = 6U;
    s->qfail = 7U;
    s->qrecv = 8U;
    s->oacc = 9U;
    s->oapp = 10U;
    s->orev = 11U;
    s->odup = 12U;
    s->uwake = 13U;
    s->utmo = 14U;
    s->isrrx = 15U;
    s->isrtx = 16U;
    s->hbok = 17U;
    s->hbdone = 18U;
    s->hbskip = 19U;
    s->hbfail = 20U;
    s->latmax = 21U;
}

static void fill_mixed(fw_heartbeat_snapshot_t *s)
{
    s->hal = 1001U;
    s->kern = 1002U;
    s->lock = 7U;
    s->fw = 42U;
    s->health = 12U;
    s->qok = 100U;
    s->qfail = 1U;
    s->qrecv = 99U;
    s->oacc = 30U;
    s->oapp = 29U;
    s->orev = 2U;
    s->odup = 1U;
    s->uwake = 10U;
    s->utmo = 29U;
    s->isrrx = 2U;
    s->isrtx = 10U;
    s->hbok = 10U;
    s->hbdone = 9U;
    s->hbskip = 1U;
    s->hbfail = 0U;
    s->latmax = 3U;
}

/* 整行精确比对 + 前后金丝雀 + 单行 CRLF。 */
static void test_exact(const fw_heartbeat_snapshot_t *s, const char *expected, size_t required)
{
    char buf[BUF_SIZE];
    char *out = &buf[CANARY_OFF];
    size_t cap = (size_t)BUF_SIZE - CANARY_OFF;
    size_t len;
    size_t j;
    int matched;

    memset(buf, (int)CANARY, sizeof(buf));
    len = fw_heartbeat_format(out, cap, s);
    CHECK(len == required);
    CHECK(len == strlen(expected));

    matched = (strcmp(out, expected) == 0);
    CHECK(matched);
    if (!matched)
    {
        printf("  actual:   [%s]\n", out);
        printf("  expected: [%s]\n", expected);
    }

    /* 仅一行：最后一个字符是 '\n'，前一个是 '\r'，整串无其它换行。 */
    CHECK(len >= 2U);
    CHECK(out[len - 2U] == '\r');
    CHECK(out[len - 1U] == '\n');
    CHECK(strchr(out, '\n') == (out + len - 1U));

    /* 前金丝雀 */
    for (j = 0U; j < CANARY_OFF; j++)
    {
        if ((unsigned char)buf[j] != (unsigned char)CANARY)
        {
            CHECK(0);
            break;
        }
    }
    /* 结尾 NUL 之后不得再写（尾部金丝雀） */
    for (j = len + 1U; j < cap; j++)
    {
        if ((unsigned char)out[j] != (unsigned char)CANARY)
        {
            CHECK(0);
            break;
        }
    }
}

/* 各容量边界：返回值恒为所需长度；截断时仍 NUL 结尾；不越界；与完整内容前缀一致。 */
static void test_truncation(const fw_heartbeat_snapshot_t *s, size_t required, const char *expected)
{
    const size_t caps[] =
    {
        0U, 1U, 2U, required - 2U, required - 1U, required,
        required + 1U, FW_HEARTBEAT_LINE_MAX, FW_HEARTBEAT_LINE_MAX + 8U
    };
    char full[FW_HEARTBEAT_LINE_MAX];
    size_t full_len;
    size_t i;

    full_len = fw_heartbeat_format(full, sizeof(full), s);
    CHECK(full_len == required);
    CHECK(strcmp(full, expected) == 0);

    for (i = 0U; i < (sizeof(caps) / sizeof(caps[0])); i++)
    {
        char buf[BUF_SIZE];
        char *out = &buf[CANARY_OFF];
        size_t cap = caps[i];
        size_t len;
        size_t content;
        size_t j;
        int clean;

        memset(buf, (int)CANARY, sizeof(buf));
        len = fw_heartbeat_format(out, cap, s);
        CHECK(len == required); /* 截断/容量不足时仍返回完整所需长度 */

        if (cap == 0U)
        {
            clean = 1;
            for (j = 0U; j < sizeof(buf); j++)
            {
                if ((unsigned char)buf[j] != (unsigned char)CANARY)
                {
                    clean = 0;
                    break;
                }
            }
            CHECK(clean == 1); /* cap==0：一个字节都不写 */
            continue;
        }

        /* 可写入的完整内容字节数：cap 含 NUL，故最多 cap-1 个字符。 */
        content = (required < (cap - 1U)) ? required : (cap - 1U);
        CHECK(memcmp(out, full, content) == 0);
        /* 始终 NUL 结尾：未截断在 required（cap>required），截断在 cap-1。 */
        CHECK(out[content] == '\0');
        CHECK(out[(cap <= required) ? (cap - 1U) : required] == '\0');

        /* 前金丝雀 */
        clean = 1;
        for (j = 0U; j < CANARY_OFF; j++)
        {
            if ((unsigned char)buf[j] != (unsigned char)CANARY)
            {
                clean = 0;
                break;
            }
        }
        CHECK(clean == 1);

        /* 尾部金丝雀：content 处为 NUL，其后所有字节都不得被改写 */
        clean = 1;
        for (j = content + 1U; j < ((size_t)BUF_SIZE - CANARY_OFF); j++)
        {
            if ((unsigned char)out[j] != (unsigned char)CANARY)
            {
                clean = 0;
                break;
            }
        }
        CHECK(clean == 1);
    }
}

static void test_null_and_required(void)
{
    fw_heartbeat_snapshot_t s;
    char buf[16];
    size_t len;
    size_t j;
    int clean;

    fill_all(&s, 0U);

    /* buf==NULL：不写，仍返回所需长度。 */
    CHECK(fw_heartbeat_format(NULL, 0U, &s) == 162U);
    CHECK(fw_heartbeat_format(NULL, FW_HEARTBEAT_LINE_MAX, &s) == 162U);

    /* s==NULL：返回 0；cap>0 时仅写空串 NUL。 */
    memset(buf, (int)CANARY, sizeof(buf));
    len = fw_heartbeat_format(buf, sizeof(buf), NULL);
    CHECK(len == 0U);
    CHECK(buf[0] == '\0');
    clean = 1;
    for (j = 1U; j < sizeof(buf); j++)
    {
        if ((unsigned char)buf[j] != (unsigned char)CANARY)
        {
            clean = 0;
            break;
        }
    }
    CHECK(clean == 1);
    CHECK(fw_heartbeat_format(NULL, 0U, NULL) == 0U);
}

int main(void)
{
    fw_heartbeat_snapshot_t s;

    CHECK(FW_HEARTBEAT_LINE_MAX == 384U);

    fill_all(&s, 0U);
    CHECK(fw_heartbeat_format(NULL, 0U, &s) == 162U);
    test_exact(&s, kAllZero, 162U);
    test_truncation(&s, 162U, kAllZero);

    fill_all(&s, 0xFFFFFFFFU);
    CHECK(fw_heartbeat_format(NULL, 0U, &s) == 351U);
    CHECK((351U + 1U) <= FW_HEARTBEAT_LINE_MAX);
    test_exact(&s, kAllMax, 351U);
    test_truncation(&s, 351U, kAllMax);

    fill_distinct(&s);
    test_exact(&s, kDistinct, strlen(kDistinct));
    test_truncation(&s, strlen(kDistinct), kDistinct);

    fill_mixed(&s);
    test_exact(&s, kMixed, strlen(kMixed));
    test_truncation(&s, strlen(kMixed), kMixed);

    test_null_and_required();

    printf("test_fw_heartbeat: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
