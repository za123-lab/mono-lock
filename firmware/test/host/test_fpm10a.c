/*
 * test_fpm10a.c — FPM10A 指纹协议核主机单测（纯 C）。
 * 覆盖：命令帧逐字节向量、参数范围与容量错误、逐字节/分段收包、垃圾前缀与重同步、
 *       长度非法、校验和错误、多帧连续、Search/Match/ReadSysPara/ReadConList 解析、
 *       索引表辅助查询、确认码名称、空指针安全。
 * 期望字节向量由协议定义手算（见每条注释），不取自实现输出。
 */
#include <stdio.h>
#include <stdint.h>
#include "fpm10a.h"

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

static int bytes_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    size_t i;

    for (i = 0U; i < n; i++)
    {
        if (a[i] != b[i])
        {
            return 0;
        }
    }
    return 1;
}

/* 独立测试用组帧器：只用于构造应答帧，避免拿被测组帧函数当期望值。 */
static uint16_t test_build_frame(uint8_t pid, const uint8_t *content, uint16_t n,
                                 uint8_t *out)
{
    uint16_t i;
    uint32_t sum;
    uint16_t len = (uint16_t)(n + 2u);

    out[0] = 0xEFu;
    out[1] = 0x01u;
    out[2] = 0xFFu;
    out[3] = 0xFFu;
    out[4] = 0xFFu;
    out[5] = 0xFFu;
    out[6] = pid;
    out[7] = (uint8_t)(len >> 8);
    out[8] = (uint8_t)(len & 0xFFu);
    for (i = 0u; i < n; i++)
    {
        out[9u + i] = content[i];
    }
    sum = (uint32_t)pid + (uint32_t)out[7] + (uint32_t)out[8];
    for (i = 0u; i < n; i++)
    {
        sum += (uint32_t)content[i];
    }
    out[9u + n] = (uint8_t)((sum >> 8) & 0xFFu);
    out[10u + n] = (uint8_t)(sum & 0xFFu);
    return (uint16_t)(11u + n);
}

/* 逐字节喂入，返回 FRAME 次数；若出现负错误码则记入 *err。 */
static int feed_count(const uint8_t *data, uint16_t len, int *err)
{
    fpm10a_parser_t p;
    uint16_t i;
    int frames = 0;

    fpm10a_parser_init(&p);
    if (err != NULL)
    {
        *err = 0;
    }
    for (i = 0u; i < len; i++)
    {
        fpm10a_feed_t r = fpm10a_parser_feed(&p, data[i]);
        if (r == FPM10A_FEED_FRAME)
        {
            frames++;
        }
        else if (r < 0)
        {
            if (err != NULL && *err == 0)
            {
                *err = (int)r;
            }
        }
    }
    return frames;
}

/* ---------------- 命令帧向量 ---------------- */

static void test_command_vectors(void)
{
    uint8_t buf[64];
    int n;
    int err;

    /* GenImg: 01 00 03 01, sum = 01+00+03+01 = 05 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x03, 0x01, 0x00, 0x05 };
        n = fpm10a_cmd_gen_img(buf, sizeof(buf));
        CHECK(n == 12);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
        err = 0;
        CHECK(feed_count(buf, (uint16_t)n, &err) == 1); /* 命令帧结构同样可被解析器识别 */
        CHECK(err == 0);
    }
    /* Img2Tz(1): 01 00 04 02 01, sum = 01+00+04+02+01 = 08 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x04, 0x02, 0x01, 0x00, 0x08 };
        n = fpm10a_cmd_img2tz(1u, buf, sizeof(buf));
        CHECK(n == 13);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* Img2Tz(2): sum = 01+00+04+02+02 = 09 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x04, 0x02, 0x02, 0x00, 0x09 };
        n = fpm10a_cmd_img2tz(2u, buf, sizeof(buf));
        CHECK(n == 13);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* Match: 01 00 03 03, sum = 01+03+03 = 07 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x03, 0x03, 0x00, 0x07 };
        n = fpm10a_cmd_match(buf, sizeof(buf));
        CHECK(n == 12);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* Search(1,0,100): 01 00 08 04 01 00 00 00 64, sum = 09+04+01+64 = 72 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x08, 0x04, 0x01, 0x00, 0x00, 0x00,
                                       0x64, 0x00, 0x72 };
        n = fpm10a_cmd_search(1u, 0u, 100u, buf, sizeof(buf));
        CHECK(n == 17);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* Search(2,0x0010,0x0020): sum = 01+08+04+02+10+20 = 3F */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x08, 0x04, 0x02, 0x00, 0x10, 0x00,
                                       0x20, 0x00, 0x3F };
        n = fpm10a_cmd_search(2u, 0x0010u, 0x0020u, buf, sizeof(buf));
        CHECK(n == 17);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* RegModel: 01 00 03 05, sum = 01+03+05 = 09 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x03, 0x05, 0x00, 0x09 };
        n = fpm10a_cmd_reg_model(buf, sizeof(buf));
        CHECK(n == 12);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* Store(1,5): 01 00 06 06 01 00 05, sum = 01+06+06+01+05 = 13 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x06, 0x06, 0x01, 0x00, 0x05, 0x00, 0x13 };
        n = fpm10a_cmd_store(1u, 5u, buf, sizeof(buf));
        CHECK(n == 15);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* LoadChar(2,999=0x03E7): sum = 01+06+07+02+03+E7 = FA */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x06, 0x07, 0x02, 0x03, 0xE7, 0x00, 0xFA };
        n = fpm10a_cmd_load_char(2u, 999u, buf, sizeof(buf));
        CHECK(n == 15);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* Delete(5,1): 01 00 07 0C 00 05 00 01, sum = 01+07+0C+05+01 = 1A */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x07, 0x0C, 0x00, 0x05, 0x00, 0x01,
                                       0x00, 0x1A };
        n = fpm10a_cmd_delete(5u, 1u, buf, sizeof(buf));
        CHECK(n == 16);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* Empty: 01 00 03 0D, sum = 01+03+0D = 11 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x03, 0x0D, 0x00, 0x11 };
        n = fpm10a_cmd_empty(buf, sizeof(buf));
        CHECK(n == 12);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* ReadSysPara: 01 00 03 0F, sum = 01+03+0F = 13 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x03, 0x0F, 0x00, 0x13 };
        n = fpm10a_cmd_read_sys_para(buf, sizeof(buf));
        CHECK(n == 12);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* ReadConList(0x1F, index_page=1): 内容 1F 01, LEN=00 04, sum = 01+04+1F+01 = 25 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x04, 0x1F, 0x01, 0x00, 0x25 };
        n = fpm10a_cmd_read_con_list(0u, buf, sizeof(buf));
        CHECK(n == 13 && buf[10] == 0u && buf[12] == 0x24u);
        CHECK(fpm10a_cmd_read_con_list(3u, buf, sizeof(buf)) == 13);
        CHECK(buf[10] == 3u && buf[12] == 0x27u);
        CHECK(fpm10a_cmd_read_con_list(4u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
        n = fpm10a_cmd_read_con_list(1u, buf, sizeof(buf));
        CHECK(n == 13);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* VerifyPwd(0): 01 00 07 13 00 00 00 00, sum = 01+07+13 = 1B */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x07, 0x13, 0x00, 0x00, 0x00, 0x00,
                                       0x00, 0x1B };
        n = fpm10a_cmd_verify_pwd(0UL, buf, sizeof(buf));
        CHECK(n == 16);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* VerifyPwd(0x12345678): sum = 01+07+13+12+34+56+78 = 12F */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x07, 0x13, 0x12, 0x34, 0x56, 0x78,
                                       0x01, 0x2F };
        n = fpm10a_cmd_verify_pwd(0x12345678UL, buf, sizeof(buf));
        CHECK(n == 16);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
    /* Cancel: 01 00 03 30, sum = 01+03+30 = 34 */
    {
        static const uint8_t exp[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
                                       0x00, 0x03, 0x30, 0x00, 0x34 };
        n = fpm10a_cmd_cancel(buf, sizeof(buf));
        CHECK(n == 12);
        CHECK(bytes_equal(buf, exp, sizeof(exp)));
    }
}

/* ---------------- 组帧参数错误 ---------------- */

static void test_build_errors(void)
{
    uint8_t buf[64];
    uint8_t big[FPM10A_MAX_CONTENT + 1u];
    uint8_t content[2] = { 0x01, 0x02 };
    uint8_t param[2] = { 0x01, 0x02 };

    /* 通用组帧。 */
    CHECK(fpm10a_build_frame(0x01u, 0xFFFFFFFFUL, NULL, 1u, buf, sizeof(buf)) ==
          FPM10A_ERR_ARG);
    CHECK(fpm10a_build_frame(0x01u, 0xFFFFFFFFUL, content, 1u, NULL, sizeof(buf)) ==
          FPM10A_ERR_ARG);
    CHECK(fpm10a_build_frame(0x01u, 0xFFFFFFFFUL, content, 0u, buf, sizeof(buf)) ==
          FPM10A_ERR_RANGE);
    CHECK(fpm10a_build_frame(0x01u, 0xFFFFFFFFUL, big, FPM10A_MAX_CONTENT + 1u,
                             buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    /* 容量恰差 1 字节。 */
    CHECK(fpm10a_build_frame(0x01u, 0xFFFFFFFFUL, content, 2u, buf, 12u) ==
          FPM10A_ERR_CAP);
    CHECK(fpm10a_build_frame(0x01u, 0xFFFFFFFFUL, content, 2u, buf, 13u) == 13);

    /* 命令参数。 */
    CHECK(fpm10a_build_command(0x01u, NULL, 1u, buf, sizeof(buf)) == FPM10A_ERR_ARG);
    CHECK(fpm10a_build_command(0x01u, param, FPM10A_MAX_PARAM + 1u, buf, sizeof(buf)) ==
          FPM10A_ERR_RANGE);
    CHECK(fpm10a_build_command(0x01u, NULL, 0u, NULL, sizeof(buf)) == FPM10A_ERR_ARG);
    CHECK(fpm10a_cmd_img2tz(0u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_img2tz(3u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);

    /* Search 范围。 */
    CHECK(fpm10a_cmd_search(1u, 0u, 0u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_search(1u, 0u, 1001u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_search(1u, 1000u, 1u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_search(1u, 999u, 2u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_search(1u, 1u, 999u, buf, sizeof(buf)) == 17);

    /* Store / LoadChar 页号。 */
    CHECK(fpm10a_cmd_store(0u, 0u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_store(1u, 1000u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_store(1u, 999u, buf, sizeof(buf)) == 15);
    CHECK(fpm10a_cmd_load_char(3u, 0u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_load_char(1u, 1000u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);

    /* Delete 范围。 */
    CHECK(fpm10a_cmd_delete(0u, 0u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_delete(1000u, 1u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_delete(999u, 2u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_delete(0u, 1001u, buf, sizeof(buf)) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_cmd_delete(999u, 1u, buf, sizeof(buf)) == 16);
}

/* ---------------- 流式解析 ---------------- */

static void test_parser_basic(void)
{
    /* GenImg ACK: EF 01 FF FF FF FF 07 00 03 00 00 0A */
    static const uint8_t ack[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                   0x00, 0x03, 0x00, 0x00, 0x0A };
    fpm10a_parser_t p;
    uint16_t i;
    fpm10a_feed_t r;

    fpm10a_parser_init(&p);
    for (i = 0u; i < (uint16_t)(sizeof(ack) - 1u); i++)
    {
        r = fpm10a_parser_feed(&p, ack[i]);
        CHECK(r == FPM10A_FEED_WAIT);
    }
    CHECK(p.frame_ready == 0u);
    r = fpm10a_parser_feed(&p, ack[sizeof(ack) - 1u]);
    CHECK(r == FPM10A_FEED_FRAME);
    CHECK(p.frames_ok == 1u);
    CHECK(fpm10a_parser_pid(&p) == 0x07u);
    CHECK(fpm10a_parser_address(&p) == 0xFFFFFFFFUL);
    CHECK(fpm10a_parser_content_len(&p) == 1u);
    CHECK(fpm10a_parser_content(&p) != NULL);
    CHECK(fpm10a_parser_content(&p)[0] == 0x00u);
    CHECK(fpm10a_parser_frame(&p) != NULL);
    CHECK(fpm10a_parser_frame_len(&p) == 12u);
    CHECK(bytes_equal(fpm10a_parser_frame(&p), ack, sizeof(ack)));
}

static void test_parser_garbage_resync(void)
{
    /* 垃圾含孤立 0xEF、EF 00、EF EF 01 后接有效 ACK。 */
    static const uint8_t stream[] = {
        0x00, 0x55, 0xEF, 0x00, 0xEF, 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
        0x00, 0x03, 0x00, 0x00, 0x0A
    };
    fpm10a_parser_t p;
    uint16_t i;
    int frames = 0;

    fpm10a_parser_init(&p);
    for (i = 0u; i < (uint16_t)sizeof(stream); i++)
    {
        if (fpm10a_parser_feed(&p, stream[i]) == FPM10A_FEED_FRAME)
        {
            frames++;
        }
    }
    CHECK(frames == 1);
    CHECK(p.frames_ok == 1u);
    CHECK(p.dropped_bytes > 0u);
    CHECK(fpm10a_parser_content(&p) != NULL);
    if (fpm10a_parser_content(&p) != NULL)
    {
        CHECK(fpm10a_parser_content(&p)[0] == 0x00u);
    }
}

static void test_parser_bad_checksum(void)
{
    /* 末字节由 0A 改错为 0B。 */
    static const uint8_t bad[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                   0x00, 0x03, 0x00, 0x00, 0x0B };
    static const uint8_t good[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                    0x00, 0x03, 0x02, 0x00, 0x0C };
    fpm10a_parser_t p;
    uint16_t i;
    fpm10a_feed_t r;
    int saw_bad = 0;
    int frames = 0;

    fpm10a_parser_init(&p);
    for (i = 0u; i < (uint16_t)sizeof(bad); i++)
    {
        r = fpm10a_parser_feed(&p, bad[i]);
        if (r == FPM10A_FEED_BAD_CHECKSUM)
        {
            saw_bad++;
        }
    }
    CHECK(saw_bad == 1);
    CHECK(p.bad_checksum == 1u);
    CHECK(p.frames_ok == 0u);
    CHECK(p.frame_ready == 0u);

    /* 校验失败后紧跟有效帧：正常收下。good: 07 00 03 02, sum=07+03+02=0C */
    for (i = 0u; i < (uint16_t)sizeof(good); i++)
    {
        r = fpm10a_parser_feed(&p, good[i]);
        if (r == FPM10A_FEED_FRAME)
        {
            frames++;
        }
    }
    CHECK(frames == 1);
    CHECK(p.frames_ok == 1u);
    CHECK(fpm10a_parser_content(&p) != NULL);
    if (fpm10a_parser_content(&p) != NULL)
    {
        CHECK(fpm10a_parser_content(&p)[0] == 0x02u);
    }
}

static void test_parser_bad_length(void)
{
    fpm10a_parser_t p;
    fpm10a_feed_t r;
    uint16_t i;
    int bad_len_events;
    /* 长度域=2（内容 0 字节，非法）。 */
    static const uint8_t len2[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                    0x00, 0x02, 0x00, 0x00 };
    /* 长度域=1027（内容 1025 > MAX_CONTENT 1024，非法）。 */
    static const uint8_t len1027[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                       0x04, 0x03 };
    /* 长度域=1026（内容 1024，合法上限）的完整超大帧。 */
    uint8_t maxframe[FPM10A_MAX_FRAME];
    uint8_t content[FPM10A_MAX_CONTENT];
    uint16_t flen;
    static const uint8_t good[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                    0x00, 0x03, 0x00, 0x00, 0x0A };

    fpm10a_parser_init(&p);
    bad_len_events = 0;
    for (i = 0u; i < (uint16_t)sizeof(len2); i++)
    {
        r = fpm10a_parser_feed(&p, len2[i]);
        if (r == FPM10A_FEED_BAD_LENGTH)
        {
            bad_len_events++;
        }
    }
    CHECK(bad_len_events == 1);
    CHECK(p.bad_length == 1u);

    bad_len_events = 0;
    for (i = 0u; i < (uint16_t)sizeof(len1027); i++)
    {
        r = fpm10a_parser_feed(&p, len1027[i]);
        if (r == FPM10A_FEED_BAD_LENGTH)
        {
            bad_len_events++;
        }
    }
    CHECK(bad_len_events == 1);
    CHECK(p.bad_length == 2u);

    /* 合法上限 1024 字节内容可以解析。 */
    for (i = 0u; i < (uint16_t)FPM10A_MAX_CONTENT; i++)
    {
        content[i] = (uint8_t)(i & 0xFFu);
    }
    flen = test_build_frame(0x02u, content, (uint16_t)FPM10A_MAX_CONTENT, maxframe);
    CHECK(flen == (uint16_t)FPM10A_MAX_FRAME);
    r = FPM10A_FEED_WAIT;
    for (i = 0u; i < flen; i++)
    {
        r = fpm10a_parser_feed(&p, maxframe[i]);
    }
    CHECK(r == FPM10A_FEED_FRAME);
    CHECK(fpm10a_parser_content_len(&p) == FPM10A_MAX_CONTENT);
    CHECK(fpm10a_parser_pid(&p) == 0x02u);

    /* 随后仍能解析普通帧（自动复位）。 */
    r = FPM10A_FEED_WAIT;
    for (i = 0u; i < (uint16_t)sizeof(good); i++)
    {
        r = fpm10a_parser_feed(&p, good[i]);
    }
    CHECK(r == FPM10A_FEED_FRAME);
    CHECK(fpm10a_parser_content_len(&p) == 1u);
    CHECK(p.frames_ok == 2u);
}

static void test_parser_multi_frame(void)
{
    uint8_t stream[32];
    /* 两帧连续：GenImg ACK + Search ACK。 */
    static const uint8_t f1[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                  0x00, 0x03, 0x00, 0x00, 0x0A };
    static const uint8_t f2[] = { 0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                  0x00, 0x07, 0x00, 0x00, 0x03, 0x00, 0x96,
                                  0x00, 0xA7 };
    fpm10a_parser_t p;
    uint16_t i;
    uint16_t total_len = (uint16_t)(sizeof(f1) + sizeof(f2));
    int frames = 0;
    uint8_t pids[2] = { 0u, 0u };

    for (i = 0u; i < (uint16_t)sizeof(f1); i++)
    {
        stream[i] = f1[i];
    }
    for (i = 0u; i < (uint16_t)sizeof(f2); i++)
    {
        stream[sizeof(f1) + i] = f2[i];
    }
    fpm10a_parser_init(&p);
    for (i = 0u; i < total_len; i++)
    {
        if (fpm10a_parser_feed(&p, stream[i]) == FPM10A_FEED_FRAME)
        {
            if (frames < 2)
            {
                pids[frames] = fpm10a_parser_content(&p)[0];
                CHECK(fpm10a_parser_pid(&p) == 0x07u);
            }
            frames++;
        }
    }
    CHECK(frames == 2);
    CHECK(pids[0] == 0x00u);
    CHECK(pids[1] == 0x00u);
    CHECK(fpm10a_parser_content(&p) != NULL);
    if (fpm10a_parser_content(&p) != NULL)
    {
        CHECK(fpm10a_parser_content_len(&p) == 5u);
        CHECK(fpm10a_parser_content(&p)[2] == 0x03u);
        CHECK(fpm10a_parser_content(&p)[4] == 0x96u);
    }
}

/* ---------------- 应答解析 ---------------- */

static void test_parse_search(void)
{
    static const uint8_t ok[] = { 0x00, 0x00, 0x03, 0x00, 0x96 }; /* ack0, page3, score150 */
    static const uint8_t nf[] = { 0x09 };
    static const uint8_t shortc[] = { 0x00, 0x00, 0x03 };
    uint8_t ack;
    uint16_t page;
    uint16_t score;

    ack = 0xFFu;
    page = 0xFFFFu;
    score = 0xFFFFu;
    CHECK(fpm10a_parse_search(ok, (uint16_t)sizeof(ok), &ack, &page, &score) == FPM10A_OK);
    CHECK(ack == 0x00u);
    CHECK(page == 3u);
    CHECK(score == 150u);

    CHECK(fpm10a_parse_search(nf, (uint16_t)sizeof(nf), &ack, &page, &score) == FPM10A_OK);
    CHECK(ack == 0x09u);
    CHECK(page == 0u);
    CHECK(score == 0u);

    CHECK(fpm10a_parse_search(shortc, (uint16_t)sizeof(shortc), &ack, &page, &score) ==
          FPM10A_ERR_SHORT);
    CHECK(fpm10a_parse_search(NULL, 5u, &ack, &page, &score) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_search(ok, 5u, NULL, &page, &score) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_search(ok, 5u, &ack, NULL, &score) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_search(ok, 5u, &ack, &page, NULL) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_search(ok, 0u, &ack, &page, &score) == FPM10A_ERR_SHORT);
    CHECK(fpm10a_parse_search(ok, 4u, &ack, &page, &score) == FPM10A_ERR_SHORT);
}

static void test_parse_match(void)
{
    static const uint8_t ok[] = { 0x00, 0x00, 0x80 };
    static const uint8_t fail[] = { 0x08 };
    uint8_t ack;
    uint16_t score;

    CHECK(fpm10a_parse_match(ok, (uint16_t)sizeof(ok), &ack, &score) == FPM10A_OK);
    CHECK(ack == 0x00u);
    CHECK(score == 128u);
    CHECK(fpm10a_parse_match(fail, 1u, &ack, &score) == FPM10A_OK);
    CHECK(ack == 0x08u);
    CHECK(score == 0u);
    CHECK(fpm10a_parse_match(ok, 2u, &ack, &score) == FPM10A_ERR_SHORT);
    CHECK(fpm10a_parse_match(NULL, 3u, &ack, &score) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_match(ok, 3u, NULL, &score) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_match(ok, 3u, &ack, NULL) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_match(ok, 0u, &ack, &score) == FPM10A_ERR_SHORT);
}

static void test_parse_sys_para(void)
{
    /* ack + 16 字节：status=0, sysid=0x0001, capacity=0x00A3(163), level=3,
     * address=0x11223344, pkt=0x0080(128), baud=0x0006。 */
    static const uint8_t ok[] = {
        0x00,
        0x00, 0x00,
        0x00, 0x01,
        0x00, 0xA3,
        0x00, 0x03,
        0x11, 0x22, 0x33, 0x44,
        0x00, 0x80,
        0x00, 0x06
    };
    static const uint8_t fail[] = { 0x01 };
    fpm10a_sys_para_t para;
    uint8_t ack;

    ack = 0xFFu;
    CHECK(fpm10a_parse_sys_para(ok, (uint16_t)sizeof(ok), &ack, &para) == FPM10A_OK);
    CHECK(ack == 0x00u);
    CHECK(para.status == 0u);
    CHECK(para.system_id == 1u);
    CHECK(para.capacity == 163u);
    CHECK(para.security_level == 3u);
    CHECK(para.device_address == 0x11223344UL);
    CHECK(para.packet_size == 128u);
    CHECK(para.baud_setting == 6u);

    ack = 0xFFu;
    para.capacity = 999u;
    CHECK(fpm10a_parse_sys_para(fail, 1u, &ack, &para) == FPM10A_OK);
    CHECK(ack == 0x01u);
    CHECK(para.capacity == 0u);
    CHECK(para.device_address == 0u);

    CHECK(fpm10a_parse_sys_para(ok, 16u, &ack, &para) == FPM10A_ERR_SHORT);
    CHECK(fpm10a_parse_sys_para(ok, 0u, &ack, &para) == FPM10A_ERR_SHORT);
    CHECK(fpm10a_parse_sys_para(NULL, 17u, &ack, &para) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_sys_para(ok, 17u, NULL, &para) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_sys_para(ok, 17u, &ack, NULL) == FPM10A_ERR_ARG);
}

static void test_parse_con_list(void)
{
    fpm10a_index_t index = {0};
    uint8_t content[34] = {0};
    const uint8_t *table = index.table;
    uint16_t table_len = 163u;

    content[1] = 0x26u; /* 页 1、2、5 */
    CHECK(fpm10a_index_append(&index, 163u, 0u, content, 33u) == FPM10A_OK);
    CHECK(index.count == 3u && index.covered == 163u);
    CHECK(fpm10a_con_list_used(table, table_len) == 3u);
    CHECK(fpm10a_con_list_page_used(table, table_len, 0u) == 0);
    CHECK(fpm10a_con_list_page_used(table, table_len, 1u) == 1);
    CHECK(fpm10a_con_list_page_used(table, table_len, 5u) == 1);
    CHECK(fpm10a_con_list_page_used(table, table_len, 6u) == 0);
    CHECK(fpm10a_con_list_page_used(table, table_len, 163u) == -1);
    CHECK(fpm10a_con_list_next_page(table, table_len, 0u) == 1u);
    CHECK(fpm10a_con_list_next_page(table, table_len, 1u) == 2u);
    CHECK(fpm10a_con_list_next_page(table, table_len, 2u) == 5u);
    CHECK(fpm10a_con_list_next_page(table, table_len, 5u) == 0xFFFFu);
    CHECK(fpm10a_con_list_next_page(table, table_len, 162u) == 0xFFFFu);
    CHECK(fpm10a_con_list_next_page(table, table_len, 0xFFFFu) == 0xFFFFu);

    index.covered = 0u;
    index.count = 0u;
    CHECK(fpm10a_index_append(NULL, 300u, 0u, content, 33u) == FPM10A_ERR_ARG);
    CHECK(fpm10a_index_append(&index, 300u, 0u, NULL, 33u) == FPM10A_ERR_ARG);
    CHECK(fpm10a_index_append(&index, 0u, 0u, content, 33u) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_index_append(&index, 1001u, 0u, content, 33u) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_index_append(&index, 300u, 1u, content, 33u) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_index_append(&index, 300u, 0u, content, 32u) == FPM10A_ERR_SHORT);
    CHECK(fpm10a_index_append(&index, 300u, 0u, content, 34u) == FPM10A_ERR_FORMAT);
    content[0] = 1u;
    CHECK(fpm10a_index_append(&index, 300u, 0u, content, 33u) == FPM10A_ERR_FORMAT);
    CHECK(index.count == 0u && index.covered == 0u);
    content[0] = 0u;
    content[1] = 0x81u;
    content[2] = 1u;
    content[32] = 0x80u;
    CHECK(fpm10a_index_append(&index, 300u, 0u, content, 33u) == FPM10A_OK);
    CHECK(index.covered == 256u && index.count == 4u);
    CHECK(table[0] && table[7] && table[8] && table[255]);
    CHECK(!table[1] && !table[2] && !table[5]);
    CHECK(fpm10a_index_append(&index, 300u, 0u, content, 33u) == FPM10A_ERR_RANGE);
    content[1] = 1u;
    content[2] = 0u;
    content[6] = 0xF8u; /* 299 有效，300..303 及 511 忽略 */
    CHECK(fpm10a_index_append(&index, 300u, 1u, content, 33u) == FPM10A_OK);
    CHECK(index.covered == 300u && index.count == 6u);
    CHECK(table[256] && table[299] && !table[298]);
    CHECK(fpm10a_index_append(&index, 300u, 2u, content, 33u) == FPM10A_ERR_RANGE);
    CHECK(fpm10a_validate_index(table, index.covered, index.count, 300u, NULL) == FPM10A_INDEX_OK);

    /* 辅助函数空指针安全。 */
    CHECK(fpm10a_con_list_used(NULL, 10u) == 0u);
    CHECK(fpm10a_con_list_page_used(NULL, 10u, 0u) == -1);
    CHECK(fpm10a_con_list_next_page(NULL, 10u, 0u) == 0xFFFFu);
}

/* ---------------- 确认码与空指针 ---------------- */

static void test_ack_and_null(void)
{
    uint8_t ack = 0xFFu;
    fpm10a_parser_t p;
    fpm10a_sys_para_t para;
    const uint8_t one = 0x00u;

    CHECK(fpm10a_parse_ack(&one, 1u, &ack) == FPM10A_OK);
    CHECK(ack == 0x00u);
    CHECK(fpm10a_parse_ack(NULL, 1u, &ack) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_ack(&one, 1u, NULL) == FPM10A_ERR_ARG);
    CHECK(fpm10a_parse_ack(&one, 0u, &ack) == FPM10A_ERR_SHORT);

    CHECK(fpm10a_ack_name(FPM10A_ACK_OK)[0] == 'O');
    CHECK(fpm10a_ack_name(FPM10A_ACK_NO_FINGER)[0] == 'N');
    CHECK(fpm10a_ack_name(FPM10A_ACK_NOT_FOUND)[0] == 'N');
    CHECK(fpm10a_ack_name(0x7Fu)[0] == 'U'); /* UNKNOWN */

    fpm10a_parser_init(NULL);
    CHECK(fpm10a_parser_feed(NULL, 0xEFu) == FPM10A_FEED_WAIT);
    CHECK(fpm10a_parser_pid(NULL) == 0u);
    CHECK(fpm10a_parser_address(NULL) == 0u);
    CHECK(fpm10a_parser_content(NULL) == NULL);
    CHECK(fpm10a_parser_content_len(NULL) == 0u);
    CHECK(fpm10a_parser_frame(NULL) == NULL);
    CHECK(fpm10a_parser_frame_len(NULL) == 0u);

    /* 未就绪帧的访问函数返回安全默认值。 */
    fpm10a_parser_init(&p);
    CHECK(fpm10a_parser_pid(&p) == 0u);
    CHECK(fpm10a_parser_address(&p) == 0u);
    CHECK(fpm10a_parser_content(&p) == NULL);
    CHECK(fpm10a_parser_content_len(&p) == 0u);
    CHECK(fpm10a_parser_frame(&p) == NULL);
    CHECK(fpm10a_parser_frame_len(&p) == 0u);
    CHECK(fpm10a_parser_feed(&p, 0xEFu) == FPM10A_FEED_WAIT);
    CHECK(fpm10a_parser_feed(&p, 0x01u) == FPM10A_FEED_WAIT);

    /* 成功确认码但缺 16 字节参数 → 短包；失败确认码不要求 16 字节参数。 */
    ack = 0xFFu;
    CHECK(fpm10a_parse_sys_para(&one, 1u, &ack, &para) == FPM10A_ERR_SHORT);
    {
        static const uint8_t fail = 0x01u;
        CHECK(fpm10a_parse_sys_para(&fail, 1u, &ack, &para) == FPM10A_OK);
        CHECK(ack == 0x01u);
        CHECK(para.capacity == 0u);
    }
}

/* 完整响应经流式解析器 + 解析函数端到端。 */
static void test_end_to_end_response(void)
{
    static const uint8_t search_content[] = { 0x00, 0x00, 0x03, 0x00, 0x96 };
    uint8_t frame[32];
    uint16_t flen;
    fpm10a_parser_t p;
    uint16_t i;
    fpm10a_feed_t r = FPM10A_FEED_WAIT;
    uint8_t ack;
    uint16_t page;
    uint16_t score;

    flen = test_build_frame(0x07u, search_content, (uint16_t)sizeof(search_content), frame);
    CHECK(flen == 16u);
    fpm10a_parser_init(&p);
    for (i = 0u; i < flen; i++)
    {
        r = fpm10a_parser_feed(&p, frame[i]);
    }
    CHECK(r == FPM10A_FEED_FRAME);
    CHECK(fpm10a_parser_pid(&p) == (uint8_t)FPM10A_PID_ACK);
    CHECK(fpm10a_parse_search(fpm10a_parser_content(&p), fpm10a_parser_content_len(&p),
                              &ack, &page, &score) == FPM10A_OK);
    CHECK(ack == 0x00u);
    CHECK(page == 3u);
    CHECK(score == 150u);
}

/* ---------------- 索引覆盖校验 fpm10a_validate_index（F05） ---------------- */

static void test_validate_index(void)
{
    uint16_t occ;

    /* 合法容量 + 完整空表：count=0，全 0。 */
    {
        static const uint8_t t[] = { 0u, 0u };
        occ = 0xFFFFu;
        CHECK(fpm10a_validate_index(t, 2u, 0u, 2u, &occ) == FPM10A_INDEX_OK);
        CHECK(occ == 0u);
    }
    /* 合法容量 + 1 页占用：count=1，表 [1,0]。 */
    {
        static const uint8_t t[] = { 1u, 0u };
        CHECK(fpm10a_validate_index(t, 2u, 1u, 2u, &occ) == FPM10A_INDEX_OK);
        CHECK(occ == 1u);
        /* occupied_out 允许为 NULL。 */
        CHECK(fpm10a_validate_index(t, 2u, 1u, 2u, NULL) == FPM10A_INDEX_OK);
    }
    /* 空表指针：拒绝。 */
    CHECK(fpm10a_validate_index(NULL, 2u, 0u, 2u, &occ) == FPM10A_INDEX_ERR_TABLE);
    /* 短表（表长 1 < 容量 2）：拒绝。 */
    {
        static const uint8_t t[] = { 0u };
        CHECK(fpm10a_validate_index(t, 1u, 0u, 2u, &occ) == FPM10A_INDEX_ERR_LEN);
    }
    /* 长表（表长 3 > 容量 2）：拒绝。 */
    {
        static const uint8_t t[] = { 0u, 0u, 0u };
        CHECK(fpm10a_validate_index(t, 3u, 0u, 2u, &occ) == FPM10A_INDEX_ERR_LEN);
    }
    /* 表长 0：拒绝。 */
    {
        static const uint8_t t[] = { 0u };
        CHECK(fpm10a_validate_index(t, 0u, 0u, 2u, &occ) == FPM10A_INDEX_ERR_LEN);
    }
    /* 未定义表项值 2：拒绝（不得当作空闲/占用）。 */
    {
        static const uint8_t t[] = { 0u, 2u };
        CHECK(fpm10a_validate_index(t, 2u, 1u, 2u, &occ) == FPM10A_INDEX_ERR_VALUE);
    }
    /* 数量冲突：count=3 > 容量 2。 */
    {
        static const uint8_t t[] = { 1u, 0u };
        CHECK(fpm10a_validate_index(t, 2u, 3u, 2u, &occ) == FPM10A_INDEX_ERR_COUNT);
    }
    /* 数量与统计不符：表 [1,0] occupied=1 但 count=2。 */
    {
        static const uint8_t t[] = { 1u, 0u };
        CHECK(fpm10a_validate_index(t, 2u, 2u, 2u, &occ) == FPM10A_INDEX_ERR_MISMATCH);
    }
    /* 可信容量非法：0 与 1001 均拒绝。 */
    {
        static const uint8_t t[] = { 0u, 0u };
        CHECK(fpm10a_validate_index(t, 2u, 0u, 0u, &occ) == FPM10A_INDEX_ERR_CAP);
        CHECK(fpm10a_validate_index(t, 2u, 0u, 1001u, &occ) == FPM10A_INDEX_ERR_CAP);
    }
    /* 容量 1000 的完整空表：通过（换个尺寸再验一次边界）。 */
    {
        static uint8_t big[1000];
        uint16_t i;
        for (i = 0u; i < 1000u; i++)
        {
            big[i] = 0u;
        }
        CHECK(fpm10a_validate_index(big, 1000u, 0u, 1000u, &occ) == FPM10A_INDEX_OK);
        CHECK(occ == 0u);
    }
}

int main(void)
{
    test_command_vectors();
    test_build_errors();
    test_parser_basic();
    test_parser_garbage_resync();
    test_parser_bad_checksum();
    test_parser_bad_length();
    test_parser_multi_frame();
    test_parse_search();
    test_parse_match();
    test_parse_sys_para();
    test_parse_con_list();
    test_validate_index();
    test_ack_and_null();
    test_end_to_end_response();

    printf("test_fpm10a: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
