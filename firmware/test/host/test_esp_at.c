/*
 * esp_at 纯 C 主机单元测试（WSL Ubuntu gcc，-std=c11 -Wall -Wextra -Werror）。
 *
 * 覆盖：
 *   1) 字符串转义与 AT 命令构造（CWJAP / CIPSTART / CIPSEND 正常与异常边界）
 *   2) 基础 AT / ATE0 / GMR（版本捕获）/ CIFSR（IP 捕获）/ CIPSTART（含 ALREADY CONNECTED）
 *   3) 异步 URC（WIFI CONNECTED / GOT IP / DISCONNECT / CONNECT / CLOSED / ready / busy）
 *   4) +IPD 二进制分流：逐字节、拆包、粘包、全字节 0x00..0xFF、载荷含伪控制文本（\r\n/OK/ERROR/CLOSED/+++/+IPD,99:）
 *   5) +IPD 异常恢复：长度 0、前导零、超限、非数字、头过长、上层消费不足 dropped 计数并保持流同步
 *   6) AT+CIPSEND 两阶段（> 提示符、全双工交错 +IPD、SEND OK / SEND FAIL / 写失败 / 途中 CLOSED）
 *   7) 透传对比模式直通与退出、超长文本行截断、超时与 uint32 时间回绕、abort 与 reset_parser
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "esp_at.h"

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
    uint8_t       tx_buf[4096];
    size_t        tx_len;
    int           tx_fail_on_call; /* >0 表示第 N 次 write 返回 -1 */
    int           tx_calls;

    uint8_t       rx_data[4096];
    size_t        rx_data_len;
    size_t        rx_cap_limit;    /* >0 限制单次 on_rx_data 最多消费字节数 */

    esp_cmd_id_t  last_cmd;
    esp_cmd_res_t last_res;
    unsigned      cmd_done_cnt;

    esp_urc_t     last_urc;
    unsigned      urc_cnt;
    unsigned      line_cnt;
    char          last_line[ESP_AT_LINE_MAX + 1u];
} mock_ctx_t;

static void mock_reset(mock_ctx_t *m)
{
    memset(m, 0, sizeof(*m));
}

static int mock_write(void *ctx, const uint8_t *data, size_t len)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    m->tx_calls++;
    if ((m->tx_fail_on_call > 0) && (m->tx_calls == m->tx_fail_on_call))
    {
        return -1;
    }
    if ((m->tx_len + len) > sizeof(m->tx_buf))
    {
        return -1;
    }
    memcpy(&m->tx_buf[m->tx_len], data, len);
    m->tx_len += len;
    return 0;
}

static size_t mock_on_rx_data(void *ctx, const uint8_t *data, size_t len)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    size_t take = len;
    if ((m->rx_cap_limit > 0u) && (take > m->rx_cap_limit))
    {
        take = m->rx_cap_limit;
    }
    if ((m->rx_data_len + take) > sizeof(m->rx_data))
    {
        take = sizeof(m->rx_data) - m->rx_data_len;
    }
    memcpy(&m->rx_data[m->rx_data_len], data, take);
    m->rx_data_len += take;
    return take;
}

static void mock_on_cmd_done(void *ctx, esp_cmd_id_t cmd, esp_cmd_res_t res)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    m->last_cmd = cmd;
    m->last_res = res;
    m->cmd_done_cnt++;
}

static void mock_on_urc(void *ctx, esp_urc_t urc)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    m->last_urc = urc;
    m->urc_cnt++;
}

static void mock_on_line(void *ctx, const char *line)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    size_t n = strlen(line);
    if (n > ESP_AT_LINE_MAX) { n = ESP_AT_LINE_MAX; }
    memcpy(m->last_line, line, n);
    m->last_line[n] = '\0';
    m->line_cnt++;
}

static void setup_esp(esp_at_t *esp, mock_ctx_t *m)
{
    esp_at_io_t io;
    mock_reset(m);
    io.write = mock_write;
    io.on_rx_data = mock_on_rx_data;
    io.on_cmd_done = mock_on_cmd_done;
    io.on_urc = mock_on_urc;
    io.on_line = mock_on_line;
    CHECK(esp_at_init(esp, &io, m) == ESP_OK);
}

static void feed_str(esp_at_t *esp, const char *s, uint32_t now_ms)
{
    esp_at_feed(esp, (const uint8_t *)s, strlen(s), now_ms);
}

static void feed_by_byte(esp_at_t *esp, const uint8_t *buf, size_t len, uint32_t now_ms)
{
    size_t i;
    for (i = 0u; i < len; i++)
    {
        esp_at_feed(esp, &buf[i], 1u, now_ms);
    }
}

static void test_builders_and_escape(void)
{
    char out[256];
    size_t n = 0u;

    /* 正常转义：\ " , */
    CHECK(esp_at_escape_str("a\\b\"c,d", out, sizeof(out), &n) == ESP_OK);
    CHECK(strcmp(out, "a\\\\b\\\"c\\,d") == 0);
    CHECK(n == 10u);

    /* 控制字符与 DEL 拒绝 */
    CHECK(esp_at_escape_str("abc\r\n", out, sizeof(out), &n) == ESP_ERR_PARAM);
    CHECK(esp_at_escape_str("abc\x01", out, sizeof(out), &n) == ESP_ERR_PARAM);
    CHECK(esp_at_escape_str("abc\x7F", out, sizeof(out), &n) == ESP_ERR_PARAM);

    /* 缓冲溢出拒绝 */
    CHECK(esp_at_escape_str("a\"b", out, 4u, &n) == ESP_ERR_OVERFLOW);
    CHECK(esp_at_escape_str(NULL, out, sizeof(out), &n) == ESP_ERR_PARAM);

    /* CWJAP 正常、空密码、空 SSID 拒绝、特殊字符转义 */
    n = esp_at_build_cwjap(out, sizeof(out), "Lab,WiFi", "p\"w\\d");
    CHECK(n > 0u);
    CHECK(strcmp(out, "AT+CWJAP=\"Lab\\,WiFi\",\"p\\\"w\\\\d\"\r\n") == 0);
    n = esp_at_build_cwjap(out, sizeof(out), "OpenAP", "");
    CHECK(n > 0u);
    CHECK(strcmp(out, "AT+CWJAP=\"OpenAP\",\"\"\r\n") == 0);
    CHECK(esp_at_build_cwjap(out, sizeof(out), "", "12345678") == 0u);
    CHECK(esp_at_build_cwjap(out, sizeof(out), "Bad\nSSID", "12345678") == 0u);

    /* CIPSTART TCP */
    n = esp_at_build_cipstart_tcp(out, sizeof(out), "192.168.1.100", 4001u);
    CHECK(n > 0u);
    CHECK(strcmp(out, "AT+CIPSTART=\"TCP\",\"192.168.1.100\",4001\r\n") == 0);
    CHECK(esp_at_build_cipstart_tcp(out, sizeof(out), "192.168.1.1", 0u) == 0u);
    CHECK(esp_at_build_cipstart_tcp(out, sizeof(out), "bad host", 4001u) == 0u);
    CHECK(esp_at_build_cipstart_tcp(out, sizeof(out), "bad\"host", 4001u) == 0u);
    CHECK(esp_at_build_cipstart_tcp(out, sizeof(out), "", 4001u) == 0u);

    /* CIPSEND */
    n = esp_at_build_cipsend(out, sizeof(out), 2048u);
    CHECK(strcmp(out, "AT+CIPSEND=2048\r\n") == 0);
    CHECK(n == strlen("AT+CIPSEND=2048\r\n"));
    CHECK(esp_at_build_cipsend(out, sizeof(out), 0u) == 0u);
    CHECK(esp_at_build_cipsend(out, sizeof(out), ESP_AT_TX_MAX_LEN + 1u) == 0u);
}

static void test_basic_commands_and_capture(void)
{
    esp_at_t esp;
    mock_ctx_t m;

    /* 参数校验 */
    CHECK(esp_at_init(NULL, NULL, NULL) == ESP_ERR_PARAM);
    setup_esp(&esp, &m);

    /* AT -> OK */
    CHECK(esp_at_cmd_at(&esp, 100u, 1000u) == ESP_OK);
    CHECK(esp_at_is_busy(&esp) == 1);
    CHECK(esp_at_cmd_at(&esp, 110u, 1000u) == ESP_ERR_BUSY);
    CHECK(m.tx_len == 4u && memcmp(m.tx_buf, "AT\r\n", 4u) == 0);
    feed_str(&esp, "\r\nOK\r\n", 120u);
    CHECK(esp_at_is_busy(&esp) == 0);
    CHECK(m.cmd_done_cnt == 1u && m.last_cmd == ESP_CMD_AT && m.last_res == ESP_RES_OK);

    /* AT+GMR 捕获版本行 */
    m.tx_len = 0u;
    CHECK(esp_at_cmd_gmr(&esp, 200u, 1000u) == ESP_OK);
    CHECK(m.tx_len == 8u && memcmp(m.tx_buf, "AT+GMR\r\n", 8u) == 0);
    feed_str(&esp, "AT version:1.7.4.0\r\nSDK version:3.0.4\r\nOK\r\n", 250u);
    CHECK(m.last_cmd == ESP_CMD_GMR && m.last_res == ESP_RES_OK);
    CHECK(strcmp(esp.gmr_buf, "AT version:1.7.4.0;SDK version:3.0.4") == 0);

    /* AT+CIFSR 捕获 STA IP */
    CHECK(esp_at_cmd_cifsr(&esp, 300u, 1000u) == ESP_OK);
    feed_str(&esp, "+CIFSR:STAIP,\"192.168.10.42\"\r\n+CIFSR:STAMAC,\"aa:bb:cc:dd:ee:ff\"\r\nOK\r\n", 320u);
    CHECK(m.last_cmd == ESP_CMD_CIFSR && m.last_res == ESP_RES_OK);
    CHECK(strcmp(esp.sta_ip, "192.168.10.42") == 0);

    /* AT+CIPSTART 收到 ALREADY CONNECTED + ERROR 不再被当成功：目标无法确认则视为冲突(W06) */
    CHECK(esp_at_cmd_cipstart_tcp(&esp, "192.168.10.1", 4001u, 400u, 2000u) == ESP_OK);
    feed_str(&esp, "ALREADY CONNECTED\r\n\r\nERROR\r\n", 450u);
    CHECK(m.last_cmd == ESP_CMD_CIPSTART && m.last_res == ESP_RES_ERROR);
    CHECK(esp.tcp_connected == 0u);

    /* 主动连接建立（CONNECT）后再主动 CIPCLOSE 应正常配对（保留原有收尾语义） */
    feed_str(&esp, "CONNECT\r\n", 460u);
    CHECK(esp.tcp_connected == 1u);
    CHECK(esp_at_cmd_cipclose(&esp, 500u, 1000u) == ESP_OK);
    feed_str(&esp, "CLOSED\r\n\r\nOK\r\n", 520u);
    CHECK(m.last_cmd == ESP_CMD_CIPCLOSE && m.last_res == ESP_RES_OK);
    CHECK(esp.tcp_connected == 0u);
    CHECK(esp.stats.urc_tcp_closed == 1u);

    /* CWJAP FAIL */
    CHECK(esp_at_cmd_cwjap(&esp, "TestAP", "SecretPass123", 600u, 10000u) == ESP_OK);
    feed_str(&esp, "+CWJAP:3\r\nFAIL\r\n", 900u);
    CHECK(m.last_cmd == ESP_CMD_CWJAP && m.last_res == ESP_RES_FAIL);
    /* 本实例此前 CIPSTART(ALREADY CONNECTED+ERROR) 已按冲突计一次失败(W06)，CWJAP FAIL 为第 2 次 */
    CHECK(esp.stats.cmd_fail == 2u);
}

static void test_urc_handling(void)
{
    esp_at_t esp;
    mock_ctx_t m;

    setup_esp(&esp, &m);
    feed_str(&esp, "WIFI CONNECTED\r\n", 10u);
    CHECK(esp.wifi_connected == 1u && esp.wifi_got_ip == 0u && m.last_urc == ESP_URC_WIFI_CONNECTED);

    feed_str(&esp, "WIFI GOT IP\r\n", 20u);
    CHECK(esp.wifi_connected == 1u && esp.wifi_got_ip == 1u && m.last_urc == ESP_URC_WIFI_GOT_IP);

    feed_str(&esp, "CONNECT\r\n", 30u);
    CHECK(esp.tcp_connected == 1u && m.last_urc == ESP_URC_TCP_CONNECT);

    /* 在途命令期间收到 busy p... 不应终止命令 */
    CHECK(esp_at_cmd_at(&esp, 40u, 1000u) == ESP_OK);
    feed_str(&esp, "busy p...\r\n", 50u);
    CHECK(esp_at_is_busy(&esp) == 1 && esp.stats.urc_busy == 1u);
    feed_str(&esp, "OK\r\n", 60u);
    CHECK(esp_at_is_busy(&esp) == 0 && m.last_res == ESP_RES_OK);

    /* 在途命令期间模块意外复位输出 ready：复位状态并中止在途命令 */
    CHECK(esp_at_cmd_at(&esp, 70u, 1000u) == ESP_OK);
    feed_str(&esp, "ready\r\n", 80u);
    CHECK(esp_at_is_busy(&esp) == 0);
    CHECK(m.last_res == ESP_RES_ABORTED);
    CHECK(esp.wifi_connected == 0u && esp.wifi_got_ip == 0u && esp.tcp_connected == 0u);
    CHECK(esp.stats.urc_ready == 1u);

    /* WIFI DISCONNECT 清空连接状态 */
    feed_str(&esp, "WIFI GOT IP\r\nCONNECT\r\nWIFI DISCONNECT\r\n", 90u);
    CHECK(esp.wifi_connected == 0u && esp.wifi_got_ip == 0u && esp.tcp_connected == 0u);
    CHECK(esp.stats.urc_wifi_disc == 1u);
}

static void test_ipd_binary_and_framing(void)
{
    esp_at_t esp;
    mock_ctx_t m;
    uint8_t all_bytes[256];
    uint8_t wire[512];
    size_t pos = 0u;
    size_t i;

    setup_esp(&esp, &m);

    /* 1) 全 0x00..0xFF 256 字节二进制，按逐字节喂入 */
    for (i = 0u; i < 256u; i++)
    {
        all_bytes[i] = (uint8_t)i;
    }
    memcpy(&wire[pos], "+IPD,256:", 9u); pos += 9u;
    memcpy(&wire[pos], all_bytes, 256u); pos += 256u;
    feed_by_byte(&esp, wire, pos, 100u);

    CHECK(esp.stats.rx_ipd_frames == 1u);
    CHECK(esp.stats.rx_ipd_bytes == 256u);
    CHECK(esp.stats.rx_ipd_dropped == 0u);
    CHECK(m.rx_data_len == 256u);
    CHECK(memcmp(m.rx_data, all_bytes, 256u) == 0);
    CHECK(esp.parse_state == ESP_PARSE_TEXT);

    /* 2) 载荷内故意嵌入伪控制文本：\r\nOK\r\nERROR\r\nCLOSED\r\n++++IPD,99:\x00\x1e\n */
    {
        static const uint8_t evil[] = "\r\nOK\r\nERROR\r\nCLOSED\r\n++++IPD,99:\x00\x1e\nready\r\n";
        size_t evil_len = sizeof(evil) - 1u;
        char hdr[32];
        size_t hlen;

        m.rx_data_len = 0u;
        esp.tcp_connected = 1u;
        CHECK(esp_at_cmd_at(&esp, 200u, 1000u) == ESP_OK);

        hlen = (size_t)snprintf(hdr, sizeof(hdr), "+IPD,%u:", (unsigned)evil_len);
        pos = 0u;
        memcpy(&wire[pos], hdr, hlen); pos += hlen;
        memcpy(&wire[pos], evil, evil_len); pos += evil_len;
        /* 紧接着真正的 OK 与另一帧 +IPD（默认 CIPDINFO=0，不带附加元数据），再接 CLOSED */
        memcpy(&wire[pos], "OK\r\n+IPD,4:\x1e{}\nCLOSED\r\n", 23u);
        pos += 23u;

        /* 一次性粘包喂入 */
        esp_at_feed(&esp, wire, pos, 210u);

        CHECK(m.last_cmd == ESP_CMD_AT && m.last_res == ESP_RES_OK);
        CHECK(esp.tcp_connected == 0u);
        CHECK(esp.stats.urc_ready == 0u); /* 载荷里的 ready 绝不能触发 URC */
        CHECK(esp.stats.urc_tcp_closed == 1u); /* 只有载荷外的 CLOSED 触发 */
        CHECK(esp.stats.rx_ipd_frames == 3u);
        CHECK(m.rx_data_len == evil_len + 4u);
        CHECK(memcmp(m.rx_data, evil, evil_len) == 0);
        CHECK(memcmp(&m.rx_data[evil_len], "\x1e{}\n", 4u) == 0);
    }

    /* 3) 前置多余 '+' 后紧跟 "+IPD,3:XYZ" */
    m.rx_data_len = 0u;
    feed_str(&esp, "++IPD,3:XYZ\r\n", 300u);
    CHECK(m.rx_data_len == 3u && memcmp(m.rx_data, "XYZ", 3u) == 0);
}

static void test_ipd_errors_and_drop_sync(void)
{
    esp_at_t esp;
    mock_ctx_t m;
    static const char *bad[] = {
        "+IPD,0:x\r\n",       /* 长度 0 */
        "+IPD,05:12345\r\n",  /* 前导零 */
        "+IPD,99999:abc\r\n", /* 超限 */
        "+IPD,abc:def\r\n",   /* 非数字 */
        "+IPD,12\r\n",        /* 头被 \r\n 中断 */
        "+IPD,1,2,3,4,5,6,7,8,9,0,1,2,3,4,5,6,7,8,9,0,1,2,3,4,5,6,7,8:\r\n" /* 头过长/附加字段 */
    };
    size_t k;

    /* 每个非法 +IPD 头单独用新实例：上报一次 parse_error、不产出二进制、进入隔离(W04) */
    for (k = 0u; k < (sizeof(bad) / sizeof(bad[0])); k++)
    {
        setup_esp(&esp, &m);
        feed_str(&esp, bad[k], 10u);
        CHECK(esp.stats.parse_errors == 1u);
        CHECK(esp.stats.rx_ipd_frames == 0u);
        CHECK(m.rx_data_len == 0u);
    }

    /* 上层缓冲满：限制 on_rx_data 每次最多收 2 字节，喂入 10 字节 +IPD 紧跟 OK */
    setup_esp(&esp, &m);
    CHECK(esp_at_cmd_at(&esp, 70u, 1000u) == ESP_OK);
    m.rx_cap_limit = 2u;
    feed_str(&esp, "+IPD,10:0123456789OK\r\n", 80u);
    CHECK(esp.stats.rx_ipd_frames == 1u);
    CHECK(esp.stats.rx_ipd_bytes == 10u);
    CHECK(esp.stats.rx_ipd_dropped == 8u);
    CHECK(m.rx_data_len == 2u && memcmp(m.rx_data, "01", 2u) == 0);
    /* 关键：即使丢弃了 8 字节，流同步仍精准，紧随其后的 OK 必须正常识别！ */
    CHECK(m.last_cmd == ESP_CMD_AT && m.last_res == ESP_RES_OK);
}

static void test_cipsend_two_stage_and_duplex(void)
{
    esp_at_t esp;
    mock_ctx_t m;
    const uint8_t payload[] = {0x1Eu, '{', '"', 'v', '"', ':', '6', '}', 0x00u, 0x0Au};

    setup_esp(&esp, &m);

    /* 正常两阶段发送，且等待 '>' 期间穿插一条 +IPD 下行帧（先建立 TCP 会话前置） */
    esp.tcp_connected = 1u;
    CHECK(esp_at_cmd_cipsend(&esp, payload, sizeof(payload), 1000u, 3000u) == ESP_OK);
    CHECK(esp.tx_state == ESP_TX_WAIT_PROMPT);
    CHECK(m.tx_len == strlen("AT+CIPSEND=10\r\n"));
    CHECK(memcmp(m.tx_buf, "AT+CIPSEND=10\r\n", m.tx_len) == 0);

    /* 等提示符前先收到 OK 和全双工 +IPD */
    feed_str(&esp, "\r\nOK\r\n+IPD,4:PING", 1020u);
    CHECK(esp.tx_state == ESP_TX_WAIT_PROMPT);
    CHECK(m.rx_data_len == 4u && memcmp(m.rx_data, "PING", 4u) == 0);

    /* 收到 '>' 提示符，自动触发发送原始 10 字节载荷 */
    m.tx_len = 0u;
    feed_str(&esp, "> ", 1030u);
    CHECK(esp.tx_state == ESP_TX_WAIT_SEND_DONE);
    CHECK(m.tx_len == sizeof(payload));
    CHECK(memcmp(m.tx_buf, payload, sizeof(payload)) == 0);

    /* 发送等待 SEND OK 期间又穿插 +IPD 和 Recv 回显 */
    feed_str(&esp, "\r\nRecv 10 bytes\r\n+IPD,4:PONG\r\nSEND OK\r\n", 1050u);
    CHECK(esp_at_is_busy(&esp) == 0);
    CHECK(m.last_cmd == ESP_CMD_CIPSEND && m.last_res == ESP_RES_OK);
    CHECK(esp.stats.tx_data_frames == 1u);
    CHECK(esp.stats.tx_data_bytes == sizeof(payload));
    CHECK(m.rx_data_len == 8u && memcmp(&m.rx_data[4], "PONG", 4u) == 0);

    /* 阶段二 SEND FAIL */
    esp.tcp_connected = 1u;
    CHECK(esp_at_cmd_cipsend(&esp, payload, sizeof(payload), 2000u, 3000u) == ESP_OK);
    feed_str(&esp, "\r\n> \r\nSEND FAIL\r\n", 2050u);
    CHECK(m.last_cmd == ESP_CMD_CIPSEND && m.last_res == ESP_RES_SEND_FAIL);

    /* 阶段二收到 CLOSED */
    esp.tcp_connected = 1u;
    CHECK(esp_at_cmd_cipsend(&esp, payload, sizeof(payload), 3000u, 3000u) == ESP_OK);
    feed_str(&esp, ">", 3010u);
    feed_str(&esp, "\r\nCLOSED\r\n", 3020u);
    CHECK(m.last_cmd == ESP_CMD_CIPSEND && m.last_res == ESP_RES_SEND_FAIL);

    /* 阶段一直接返回 ERROR（例如未连 TCP） */
    esp.tcp_connected = 1u;
    CHECK(esp_at_cmd_cipsend(&esp, payload, sizeof(payload), 4000u, 3000u) == ESP_OK);
    feed_str(&esp, "\r\nERROR\r\n", 4010u);
    CHECK(m.last_cmd == ESP_CMD_CIPSEND && m.last_res == ESP_RES_ERROR);

    /* 阶段二底层 write 失败 */
    esp.tcp_connected = 1u;
    m.tx_calls = 0;
    m.tx_fail_on_call = 2;
    CHECK(esp_at_cmd_cipsend(&esp, payload, sizeof(payload), 5000u, 3000u) == ESP_OK);
    feed_str(&esp, ">", 5010u);
    CHECK(esp_at_is_busy(&esp) == 0);
    CHECK(m.last_cmd == ESP_CMD_CIPSEND && m.last_res == ESP_RES_SEND_FAIL);
}

static void test_timeout_wrap_passthrough_and_truncation(void)
{
    esp_at_t esp;
    mock_ctx_t m;
    char long_line[ESP_AT_LINE_MAX + 40u];

    setup_esp(&esp, &m);

    /* uint32 回绕超时：now=0xFFFFFF00, timeout=0x200 => deadline=0x00000100 */
    CHECK(esp_at_cmd_at(&esp, 0xFFFFFF00u, 0x200u) == ESP_OK);
    esp_at_tick(&esp, 0xFFFFFFFFu);
    CHECK(esp_at_is_busy(&esp) == 1);
    esp_at_tick(&esp, 0x000000FFu);
    CHECK(esp_at_is_busy(&esp) == 1);
    esp_at_tick(&esp, 0x00000100u);
    CHECK(esp_at_is_busy(&esp) == 0);
    CHECK(m.last_cmd == ESP_CMD_AT && m.last_res == ESP_RES_TIMEOUT);
    CHECK(esp.stats.cmd_timeouts == 1u);

    /* 超长文本行截断保护 */
    memset(long_line, 'A', sizeof(long_line) - 3u);
    long_line[sizeof(long_line) - 3u] = '\r';
    long_line[sizeof(long_line) - 2u] = '\n';
    long_line[sizeof(long_line) - 1u] = '\0';
    feed_str(&esp, long_line, 10u);
    CHECK(esp.stats.line_truncated == 1u);
    CHECK(strlen(m.last_line) == ESP_AT_LINE_MAX);

    /* 透传模式直通任意字节（包括 OK/CLOSED/+IPD），期间禁止发 AT 命令 */
    CHECK(esp_at_set_passthrough(&esp, 1) == ESP_OK);
    CHECK(esp_at_cmd_at(&esp, 20u, 1000u) == ESP_ERR_STATE);
    m.rx_data_len = 0u;
    feed_str(&esp, "OK\r\n+IPD,5:12345CLOSED\r\n+++", 30u);
    CHECK(m.rx_data_len == strlen("OK\r\n+IPD,5:12345CLOSED\r\n+++"));
    CHECK(esp.stats.urc_tcp_closed == 0u);
    CHECK(esp_at_set_passthrough(&esp, 0) == ESP_OK);
    CHECK(esp_at_cmd_at(&esp, 40u, 1000u) == ESP_OK);
    esp_at_abort_cmd(&esp);
    CHECK(esp_at_is_busy(&esp) == 0 && m.last_res == ESP_RES_ABORTED);

    /* reset_parser 中止在途命令并恢复文本态 */
    CHECK(esp_at_cmd_at(&esp, 50u, 1000u) == ESP_OK);
    feed_str(&esp, "+IPD,100:abc", 60u);
    CHECK(esp.parse_state == ESP_PARSE_IPD_DATA);
    esp_at_reset_parser(&esp);
    CHECK(esp.parse_state == ESP_PARSE_TEXT && esp.ipd_remaining == 0u);
    CHECK(esp_at_is_busy(&esp) == 0 && m.last_res == ESP_RES_ABORTED);
}

/* W03：断链（CLOSED / WIFI DISCONNECT / ready）发生在等提示符阶段时必须撤销发送事务，
 * 只写了 AT+CIPSEND 命令一次、绝不写载荷，迟到 '>' 无效，上层只收到一次失败。 */
static void test_w03_disconnect_before_prompt(void)
{
    esp_at_t esp;
    mock_ctx_t m;
    const uint8_t payload[] = { 1u, 2u, 3u, 4u };

    /* 等提示符阶段注入 CLOSED */
    setup_esp(&esp, &m);
    feed_str(&esp, "CONNECT\r\n", 5u);
    CHECK(esp.tcp_connected == 1u);
    CHECK(esp_at_cmd_cipsend(&esp, payload, sizeof(payload), 100u, 3000u) == ESP_OK);
    CHECK(m.tx_calls == 1);
    feed_str(&esp, "CLOSED\r\n", 110u);
    CHECK(esp.tcp_connected == 0u);
    CHECK(esp_at_is_busy(&esp) == 0);
    feed_str(&esp, ">", 120u);
    CHECK(m.tx_calls == 1);
    CHECK(m.cmd_done_cnt == 1u);
    CHECK(m.last_res != ESP_RES_OK);

    /* 等提示符阶段注入 WIFI DISCONNECT */
    setup_esp(&esp, &m);
    feed_str(&esp, "CONNECT\r\n", 5u);
    CHECK(esp_at_cmd_cipsend(&esp, payload, sizeof(payload), 100u, 3000u) == ESP_OK);
    feed_str(&esp, "WIFI DISCONNECT\r\n", 110u);
    CHECK(esp_at_is_busy(&esp) == 0);
    feed_str(&esp, ">", 120u);
    CHECK(m.tx_calls == 1);

    /* 等提示符阶段注入 ready（模块复位） */
    setup_esp(&esp, &m);
    feed_str(&esp, "CONNECT\r\n", 5u);
    CHECK(esp_at_cmd_cipsend(&esp, payload, sizeof(payload), 100u, 3000u) == ESP_OK);
    feed_str(&esp, "ready\r\n", 110u);
    CHECK(esp_at_is_busy(&esp) == 0);
    feed_str(&esp, ">", 120u);
    CHECK(m.tx_calls == 1);
}

/* W04：非法 +IPD 长度头产生可查错误、绝不完成在途 AT；合法 2048 字节逐字节原样透传。 */
static void test_w04_malformed_ipd(void)
{
    esp_at_t esp;
    mock_ctx_t m;
    uint8_t big[2048];
    uint8_t wire[16u + 2048u];
    size_t i;
    size_t pos;

    /* 非法头后迟到的 OK 不得完成命令 */
    setup_esp(&esp, &m);
    CHECK(esp_at_cmd_at(&esp, 100u, 5000u) == ESP_OK);
    feed_str(&esp, "+IPD,x:", 150u);
    CHECK(esp.stats.parse_errors >= 1u);
    feed_str(&esp, "OK\r\n", 160u);
    /* 非法头后失同步：迟到的 OK 不得完成命令（命令未回调，避免 0==ESP_RES_OK 歧义） */
    CHECK(m.cmd_done_cnt == 0u);

    /* 合法 2048 字节，逐字节喂入，内容原样、载荷内控制词不触发 URC */
    setup_esp(&esp, &m);
    for (i = 0u; i < sizeof(big); i++)
    {
        big[i] = (uint8_t)((i * 7u) + 1u);
    }
    pos = 0u;
    memcpy(&wire[pos], "+IPD,2048:", 10u); pos += 10u;
    memcpy(&wire[pos], big, 2048u); pos += 2048u;
    feed_by_byte(&esp, wire, pos, 200u);
    CHECK(esp.stats.rx_ipd_frames == 1u);
    CHECK(esp.stats.rx_ipd_bytes == 2048u);
    CHECK(esp.stats.urc_ready == 0u);
    CHECK(m.rx_data_len == 2048u && memcmp(m.rx_data, big, 2048u) == 0);
}

/* W05：先判到期再解释输入；9ms 成功，10/11ms 超时且只回调一次；取消后旧 OK 不污染新命令。 */
static void test_w05_deadline_first(void)
{
    esp_at_t esp;
    mock_ctx_t m;

    setup_esp(&esp, &m);
    CHECK(esp_at_cmd_at(&esp, 0u, 10u) == ESP_OK);
    feed_str(&esp, "OK\r\n", 9u);
    CHECK(m.last_res == ESP_RES_OK);
    CHECK(m.cmd_done_cnt == 1u);

    setup_esp(&esp, &m);
    CHECK(esp_at_cmd_at(&esp, 0u, 10u) == ESP_OK);
    feed_str(&esp, "OK\r\n", 10u);
    CHECK(m.last_res == ESP_RES_TIMEOUT);
    CHECK(m.cmd_done_cnt == 1u);

    setup_esp(&esp, &m);
    CHECK(esp_at_cmd_at(&esp, 0u, 10u) == ESP_OK);
    feed_str(&esp, "OK\r\n", 11u);
    CHECK(m.last_res == ESP_RES_TIMEOUT);
    CHECK(m.cmd_done_cnt == 1u);

    /* 取消后旧 OK 不得完成新命令 */
    setup_esp(&esp, &m);
    CHECK(esp_at_cmd_at(&esp, 0u, 10u) == ESP_OK);
    esp_at_abort_cmd(&esp);
    CHECK(m.last_res == ESP_RES_ABORTED);
    feed_str(&esp, "OK\r\n", 5u);
    CHECK(esp_at_cmd_at(&esp, 6u, 100u) == ESP_OK);
    CHECK(esp_at_is_busy(&esp) == 1);
}

/* W06：未知对端返回 ALREADY CONNECTED + ERROR 不得标记成功；已有连接时明确拒绝新 tcp。 */
static void test_w06_wrong_peer(void)
{
    esp_at_t esp;
    mock_ctx_t m;

    setup_esp(&esp, &m);
    CHECK(esp_at_cmd_cipstart_tcp(&esp, "B", 4002u, 100u, 2000u) == ESP_OK);
    feed_str(&esp, "ALREADY CONNECTED\r\nERROR\r\n", 150u);
    CHECK(m.last_res != ESP_RES_OK);
    CHECK(esp.tcp_connected == 0u);

    setup_esp(&esp, &m);
    feed_str(&esp, "CONNECT\r\n", 5u);
    CHECK(esp.tcp_connected == 1u);
    CHECK(esp_at_cmd_cipstart_tcp(&esp, "B", 4002u, 100u, 2000u) == ESP_ERR_STATE);
    CHECK(m.tx_calls == 0);
}

int main(void)
{
    test_builders_and_escape();
    test_basic_commands_and_capture();
    test_urc_handling();
    test_ipd_binary_and_framing();
    test_ipd_errors_and_drop_sync();
    test_cipsend_two_stage_and_duplex();
    test_timeout_wrap_passthrough_and_truncation();
    test_w03_disconnect_before_prompt();
    test_w04_malformed_ipd();
    test_w05_deadline_first();
    test_w06_wrong_peer();

    printf("test_esp_at: %u checks, %u passed, %u failed\n",
           g_checks, g_checks - g_failed, g_failed);
    return (g_failed == 0u) ? 0 : 1;
}
