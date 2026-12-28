/*
 * wifi_setup_at 主机单元测试（v0.5.0 / P1 新增：AP 多连接 AT 引擎）。
 * 覆盖：命令事务 OK/ERROR/超时/忙、+IPD,<id>,<len>: 分流与分片/粘包/正文含 AT 字样、
 *       非法头失步、IPD 超时、CIPSEND 分块、CWJAP/CWSAP 转义构造、escape 边界。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "wifi_setup_at.h"

static unsigned g_checks = 0u;
static unsigned g_failed = 0u;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

typedef struct
{
    uint8_t  tx[8192];
    size_t   tx_len;
    char     lines[64][256];
    int      line_count;
    int      ok_line_seen;        /* 是否收到过内容为 "OK" 的文本行 */
    int      ipd_count;
    uint8_t  last_link;
    uint8_t  ipd[512];
    size_t   ipd_len;
    int      done_count;
    int      last_ok;
} ctx_t;

static int cb_write(void *user, const uint8_t *data, size_t len)
{
    ctx_t *c = (ctx_t *)user;
    if ((c->tx_len + len) > sizeof(c->tx)) { return -1; }
    memcpy(&c->tx[c->tx_len], data, len);
    c->tx_len += len;
    return 0;
}

static void cb_line(void *user, const char *line)
{
    ctx_t *c = (ctx_t *)user;
    if (strcmp(line, "OK") == 0) { c->ok_line_seen = 1; }
    if (c->line_count < 64)
    {
        snprintf(c->lines[c->line_count], sizeof(c->lines[0]), "%s", line);
        c->line_count++;
    }
}

static void cb_done(void *user, int ok)
{
    ctx_t *c = (ctx_t *)user;
    c->done_count++;
    c->last_ok = ok;
}

static size_t cb_ipd(void *user, uint8_t link, const uint8_t *data, size_t len)
{
    ctx_t *c = (ctx_t *)user;
    size_t take = len;
    c->ipd_count++;
    c->last_link = link;
    if ((c->ipd_len + take) > sizeof(c->ipd)) { take = sizeof(c->ipd) - c->ipd_len; }
    memcpy(&c->ipd[c->ipd_len], data, take);
    c->ipd_len += take;
    return len; /* 全部消费 */
}

static void feed_str(wifi_setup_at_t *at, const char *s, uint32_t now)
{
    wifi_setup_at_feed(at, (const uint8_t *)s, strlen(s), now);
}

static void feed_bin(wifi_setup_at_t *at, const uint8_t *d, size_t n, uint32_t now)
{
    wifi_setup_at_feed(at, d, n, now);
}

static void make(wifi_setup_at_t *at, ctx_t *c, wsa_io_t *io)
{
    memset(c, 0, sizeof(*c));
    memset(io, 0, sizeof(*io));
    io->write = cb_write;
    io->on_line = cb_line;
    io->on_cmd_done = cb_done;
    io->on_ipd = cb_ipd;
    CHECK(wifi_setup_at_init(at, io, c) == WSA_OK);
}

static void reset_tx(ctx_t *c)
{
    c->tx_len = 0u;
    memset(c->tx, 0, sizeof(c->tx));
}

static int has_bytes(const uint8_t *hay, size_t hay_len, const char *needle)
{
    size_t n = strlen(needle);
    size_t i;
    if (n == 0u) { return 1; }
    if (n > hay_len) { return 0; }
    for (i = 0u; (i + n) <= hay_len; i++)
    {
        if (memcmp(&hay[i], needle, n) == 0) { return 1; }
    }
    return 0;
}

static int find_line(ctx_t *c, const char *s)
{
    int i;
    for (i = 0; i < c->line_count; i++)
    {
        if (strcmp(c->lines[i], s) == 0) { return 1; }
    }
    return 0;
}

static void test_exec_ok_error(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;

    make(&at, &c, &io);
    reset_tx(&c);
    CHECK(wifi_setup_at_exec(&at, "AT", now, 1000u) == WSA_OK);
    CHECK(has_bytes(c.tx, c.tx_len, "AT\r\n"));
    CHECK(wifi_setup_at_is_busy(&at) == 1);
    /* 忙时再发被拒 */
    CHECK(wifi_setup_at_exec(&at, "ATE0", now, 1000u) == WSA_ERR_BUSY);
    feed_str(&at, "OK\r\n", now + 5u);
    CHECK(c.done_count == 1 && c.last_ok == 1);
    CHECK(wifi_setup_at_is_busy(&at) == 0);

    reset_tx(&c);
    CHECK(wifi_setup_at_exec(&at, "AT+CWJAP", now, 1000u) == WSA_OK);
    feed_str(&at, "ERROR\r\n", now + 5u);
    CHECK(c.done_count == 2 && c.last_ok == 0);

    /* DATA 行 + OK（回查命令）：数据行上报，OK 结束 */
    c.line_count = 0;
    c.ok_line_seen = 0;
    reset_tx(&c);
    CHECK(wifi_setup_at_exec(&at, "AT+CIFSR", now, 1000u) == WSA_OK);
    feed_str(&at, "+CIFSR:APIP,\"192.168.4.1\"\r\n+CIFSR:STAIP,\"0.0.0.0\"\r\nOK\r\n", now + 6u);
    CHECK(c.done_count == 3 && c.last_ok == 1);
    CHECK(find_line(&c, "+CIFSR:APIP,\"192.168.4.1\""));
    CHECK(find_line(&c, "+CIFSR:STAIP,\"0.0.0.0\""));
}

static void test_exec_timeout(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;

    make(&at, &c, &io);
    CHECK(wifi_setup_at_exec(&at, "AT", now, 100u) == WSA_OK);
    wifi_setup_at_tick(&at, now + 99u);
    CHECK(c.done_count == 0);
    wifi_setup_at_tick(&at, now + 100u);
    CHECK(c.done_count == 1 && c.last_ok == 0);
    CHECK(at.stats.cmd_fail == 1u);
}

static void test_ipd_basic_and_link(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;

    make(&at, &c, &io);
    feed_str(&at, "+IPD,2,5:hello", now);
    CHECK(c.ipd_count == 1);
    CHECK(c.last_link == 2u);
    CHECK(c.ipd_len == 5u && memcmp(c.ipd, "hello", 5u) == 0);
    CHECK(at.stats.rx_ipd_frames == 1u);
}

static void test_ipd_fragmented_byte_by_byte(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;
    const char *s = "+IPD,0,12:GET / HTTP\r\n";
    size_t i;

    make(&at, &c, &io);
    for (i = 0u; i < strlen(s); i++)
    {
        feed_bin(&at, (const uint8_t *)&s[i], 1u, now + (uint32_t)i);
    }
    /* 逐字节喂入时 on_ipd 会按分片多次回调，应聚合出完整正文，连接号一致 */
    CHECK(c.ipd_count >= 1);
    CHECK(c.last_link == 0u);
    CHECK(c.ipd_len == 12u && memcmp(c.ipd, "GET / HTTP\r\n", 12u) == 0);
}

static void test_ipd_glued_frames(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;

    make(&at, &c, &io);
    feed_str(&at, "+IPD,0,3:AAA+IPD,1,3:BBB", now);
    CHECK(c.ipd_count == 2);
    CHECK(c.ipd_len == 6u && memcmp(c.ipd, "AAABBB", 6u) == 0);
    CHECK(at.stats.rx_ipd_frames == 2u);
}

static void test_ipd_body_contains_at_tokens(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;
    /* 正文恰好是 "OK\r\n+IPD,"（9 字节），绝不能被当命令事件或新帧头 */
    const char *body = "OK\r\n+IPD,";

    make(&at, &c, &io);
    feed_str(&at, "+IPD,0,9:", now);
    feed_bin(&at, (const uint8_t *)body, 9u, now);
    CHECK(c.ipd_count == 1);
    CHECK(c.ipd_len == 9u && memcmp(c.ipd, body, 9u) == 0);
    CHECK(c.ok_line_seen == 0);       /* 正文里的 OK 不得当文本行 */
    CHECK(c.done_count == 0);         /* 不得误判命令结束 */
    CHECK(c.line_count == 0);         /* 不应产生任何文本行 */
    CHECK(at.stats.rx_ipd_frames == 1u);
}

static void test_ipd_invalid_head_desync(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;

    make(&at, &c, &io);
    /* 缺少 id 段 */
    feed_str(&at, "+IPD,,5:hello", now);
    CHECK(at.stats.parse_errors >= 1u);
    CHECK(at.parse_state == WSA_PARSE_DESYNC);
    CHECK(c.ipd_count == 0);

    /* 前导零长度 */
    make(&at, &c, &io);
    feed_str(&at, "+IPD,0,05:x", now);
    CHECK(at.stats.parse_errors >= 1u);
    CHECK(at.parse_state == WSA_PARSE_DESYNC);

    /* 连接号越界 */
    make(&at, &c, &io);
    feed_str(&at, "+IPD,9,1:x", now);
    CHECK(at.stats.parse_errors >= 1u);
    CHECK(at.parse_state == WSA_PARSE_DESYNC);

    /* 超长 */
    make(&at, &c, &io);
    feed_str(&at, "+IPD,0,2049:x", now);
    CHECK(at.stats.parse_errors >= 1u);
    CHECK(at.parse_state == WSA_PARSE_DESYNC);
}

static void test_ipd_timeout(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;

    make(&at, &c, &io);
    feed_str(&at, "+IPD,0,10:abc", now);   /* 只喂 3/10 字节 */
    CHECK(at.parse_state == WSA_PARSE_IPD_DATA);
    wifi_setup_at_tick(&at, now + WSA_IPD_TIMEOUT_MS + 1u);
    CHECK(at.parse_state == WSA_PARSE_DESYNC);
    CHECK(at.stats.parse_errors >= 1u);
}

static void test_cipsend_chunk(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;
    const uint8_t payload[3] = {'a', 'b', 'c'};

    make(&at, &c, &io);
    reset_tx(&c);
    CHECK(wifi_setup_at_send(&at, 0u, payload, 3u, now, 500u) == WSA_OK);
    CHECK(has_bytes(c.tx, c.tx_len, "AT+CIPSEND=0,3\r\n"));
    /* 提示符前不得发送正文 */
    CHECK(!has_bytes(c.tx, c.tx_len, "abc"));
    feed_str(&at, "> ", now + 2u);
    CHECK(has_bytes(c.tx, c.tx_len, "abc"));
    CHECK(c.done_count == 0);
    feed_str(&at, "SEND OK\r\n", now + 4u);
    CHECK(c.done_count == 1 && c.last_ok == 1);
    CHECK(at.stats.cmd_ok == 1u);
}

static void test_escape_and_cwjap_cwsap(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;
    char out[64];
    size_t outlen = 0u;

    /* escape: 逗号/引号/反斜杠各加反斜杠 */
    CHECK(wifi_setup_at_escape("a,b", out, sizeof(out), &outlen) == WSA_OK);
    CHECK(strcmp(out, "a\\,b") == 0 && outlen == 4u);
    CHECK(wifi_setup_at_escape("q\"x", out, sizeof(out), &outlen) == WSA_OK);
    CHECK(strcmp(out, "q\\\"x") == 0);
    CHECK(wifi_setup_at_escape("b\\s", out, sizeof(out), &outlen) == WSA_OK);
    CHECK(strcmp(out, "b\\\\s") == 0);
    /* 控制字符拒绝 */
    CHECK(wifi_setup_at_escape("a\nb", out, sizeof(out), &outlen) == WSA_ERR_PARAM);

    make(&at, &c, &io);
    reset_tx(&c);
    CHECK(wifi_setup_at_cwjap(&at, 0, "my,ap", "p@ss\"word", now, 1000u) == WSA_OK);
    CHECK(has_bytes(c.tx, c.tx_len, "AT+CWJAP_CUR=\"my\\,ap\",\"p@ss\\\"word\"\r\n"));
    feed_str(&at, "OK\r\n", now + 3u);
    CHECK(c.done_count == 1 && c.last_ok == 1);

    reset_tx(&c);
    CHECK(wifi_setup_at_cwsap(&at, "SmartLock-1234", "ApPass,99", 6, 3, now, 1000u) == WSA_OK);
    CHECK(has_bytes(c.tx, c.tx_len,
                    "AT+CWSAP_CUR=\"SmartLock-1234\",\"ApPass\\,99\",6,3\r\n"));

    /* DEF 变体 */
    reset_tx(&c);
    feed_str(&at, "OK\r\n", now + 4u); /* 结束上一条 */
    CHECK(wifi_setup_at_cwjap(&at, 1, "ap2", "pw2word8", now, 1000u) == WSA_OK);
    CHECK(has_bytes(c.tx, c.tx_len, "AT+CWJAP_DEF=\"ap2\",\"pw2word8\"\r\n"));
    reset_tx(&c);
    feed_str(&at, "OK\r\n", now + 5u);
    /* CWSAP_DEF：用于切 AP 前预置受保护默认热点 */
    CHECK(wifi_setup_at_cwsap_ex(&at, 1, "SmartLock-1234", "ApPass,99", 6, 3, now, 1000u) == WSA_OK);
    CHECK(has_bytes(c.tx, c.tx_len,
                    "AT+CWSAP_DEF=\"SmartLock-1234\",\"ApPass\\,99\",6,3\r\n"));
    reset_tx(&c);
    feed_str(&at, "OK\r\n", now + 6u);
    /* use_def=0 与旧接口等价 */
    CHECK(wifi_setup_at_cwsap_ex(&at, 0, "s", "12345678", 6, 3, now, 1000u) == WSA_OK);
    CHECK(has_bytes(c.tx, c.tx_len, "AT+CWSAP_CUR=\"s\",\"12345678\",6,3\r\n"));
    feed_str(&at, "OK\r\n", now + 7u);
}

static void test_abort_and_reset(void)
{
    wifi_setup_at_t at;
    ctx_t c;
    wsa_io_t io;
    uint32_t now = 100u;

    make(&at, &c, &io);
    CHECK(wifi_setup_at_exec(&at, "AT", now, 1000u) == WSA_OK);
    wifi_setup_at_abort(&at);
    CHECK(c.done_count == 1 && c.last_ok == 0);
    CHECK(wifi_setup_at_is_busy(&at) == 0);

    /* 失步后可 reset 恢复文本解析 */
    feed_str(&at, "+IPD,0,05:x", now);
    CHECK(at.parse_state == WSA_PARSE_DESYNC);
    wifi_setup_at_reset_parser(&at);
    CHECK(at.parse_state == WSA_PARSE_TEXT);
    feed_str(&at, "+IPD,0,2:hi", now);
    CHECK(c.ipd_count == 1 && c.ipd_len == 2u);
}

int main(void)
{
    test_exec_ok_error();
    test_exec_timeout();
    test_ipd_basic_and_link();
    test_ipd_fragmented_byte_by_byte();
    test_ipd_glued_frames();
    test_ipd_body_contains_at_tokens();
    test_ipd_invalid_head_desync();
    test_ipd_timeout();
    test_cipsend_chunk();
    test_escape_and_cwjap_cwsap();
    test_abort_and_reset();

    if (g_failed != 0u)
    {
        fprintf(stderr, "wifi_setup_at: %u/%u checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("wifi_setup_at: %u checks passed\n", g_checks);
    return 0;
}