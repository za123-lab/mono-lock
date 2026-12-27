/*
 * ESP-01 / ESP8266 纯 C AT 驱动核与二进制分流解析器实现。说明见 esp_at.h。
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "esp_at.h"
#include "lock_deadline.h"

#ifdef NET_TLS_DIAG
/* 诊断构建：把命令终态/关键节点写入 net_link.c 的 RAM 环形记录（由 J-Link 读取）。 */
extern void esp_at_diag_res(esp_cmd_id_t cmd, esp_cmd_res_t res);
extern void net_link_diag_ring(const char *line);
#define ESP_DIAG_TAG(s) net_link_diag_ring(s)
#else
#define ESP_DIAG_TAG(s) ((void)0)
#endif

static const char s_ipd_prefix[5] = {'+', 'I', 'P', 'D', ','};

#ifdef NET_TLS_DIAG
/* 诊断构建：无符号十进制追加（仅诊断标签使用）。 */
static size_t esp_diag_u32(char *b, size_t p, size_t cap, uint32_t v)
{
    char t[10];
    size_t n = 0u;

    if (v == 0u)
    {
        t[n++] = '0';
    }
    while (v > 0u)
    {
        t[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while ((n > 0u) && ((p + 1u) < cap))
    {
        b[p++] = t[--n];
    }
    b[p] = '\0';
    return p;
}

/* 诊断构建：统计等待 CIPSEND 提示符期间真正到达解析器的字节数（不再逐字节写环，避免淹没有效记录）。 */
static uint8_t s_diag_prompt_n;
static void esp_diag_prompt_byte(uint8_t b, esp_at_t *esp)
{
    (void)b;
    (void)esp;
    s_diag_prompt_n++;
}
#endif

/* 防止编译器优化掉敏感栈缓冲清零。 */
static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len > 0u)
    {
        *p++ = 0u;
        len--;
    }
}

static size_t append_str(char *dst, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        if ((pos + 1u) >= cap)
        {
            return 0u;
        }
        dst[pos++] = *s++;
    }
    dst[pos] = '\0';
    return pos;
}

static size_t append_u32(char *dst, size_t cap, size_t pos, uint32_t v)
{
    char tmp[12];
    size_t n = 0u;

    if (v == 0u)
    {
        tmp[n++] = '0';
    }
    else
    {
        while (v > 0u)
        {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u)
    {
        if ((pos + 1u) >= cap)
        {
            return 0u;
        }
        dst[pos++] = tmp[--n];
    }
    dst[pos] = '\0';
    return pos;
}

esp_err_t esp_at_escape_str(const char *src, char *dst, size_t dst_cap, size_t *out_len)
{
    size_t pos = 0u;

    if ((src == NULL) || (dst == NULL) || (dst_cap == 0u))
    {
        return ESP_ERR_PARAM;
    }

    while (*src != '\0')
    {
        uint8_t c = (uint8_t)(*src);
        if ((c < 0x20u) || (c == 0x7Fu))
        {
            dst[0] = '\0';
            return ESP_ERR_PARAM;
        }
        if ((c == (uint8_t)'\\') || (c == (uint8_t)'"') || (c == (uint8_t)','))
        {
            if ((pos + 2u) >= dst_cap)
            {
                dst[0] = '\0';
                return ESP_ERR_OVERFLOW;
            }
            dst[pos++] = '\\';
            dst[pos++] = (char)c;
        }
        else
        {
            if ((pos + 1u) >= dst_cap)
            {
                dst[0] = '\0';
                return ESP_ERR_OVERFLOW;
            }
            dst[pos++] = (char)c;
        }
        src++;
    }

    dst[pos] = '\0';
    if (out_len != NULL)
    {
        *out_len = pos;
    }
    return ESP_OK;
}

size_t esp_at_build_cwjap(char *dst, size_t dst_cap, const char *ssid, const char *pwd)
{
    /* 转义工作区改为单任务独占静态区并用后擦除，削减 join 路径栈占用(S02) */
    static char esc_ssid[96];
    static char esc_pwd[130];
    size_t pos = 0u;
    size_t ssid_len = 0u;
    size_t pwd_len = 0u;

    if ((dst == NULL) || (dst_cap == 0u) || (ssid == NULL) || (pwd == NULL))
    {
        return 0u;
    }
    if (ssid[0] == '\0')
    {
        return 0u;
    }
    if (esp_at_escape_str(ssid, esc_ssid, sizeof(esc_ssid), &ssid_len) != ESP_OK)
    {
        secure_zero(esc_ssid, sizeof(esc_ssid));
        return 0u;
    }
    if (esp_at_escape_str(pwd, esc_pwd, sizeof(esc_pwd), &pwd_len) != ESP_OK)
    {
        secure_zero(esc_ssid, sizeof(esc_ssid));
        secure_zero(esc_pwd, sizeof(esc_pwd));
        return 0u;
    }
    (void)ssid_len;
    (void)pwd_len;

    pos = append_str(dst, dst_cap, pos, "AT+CWJAP=\"");
    if (pos != 0u) { pos = append_str(dst, dst_cap, pos, esc_ssid); }
    if (pos != 0u) { pos = append_str(dst, dst_cap, pos, "\",\""); }
    if (pos != 0u) { pos = append_str(dst, dst_cap, pos, esc_pwd); }
    if (pos != 0u) { pos = append_str(dst, dst_cap, pos, "\"\r\n"); }

    secure_zero(esc_ssid, sizeof(esc_ssid));
    secure_zero(esc_pwd, sizeof(esc_pwd));
    if (pos == 0u)
    {
        secure_zero(dst, dst_cap);
    }
    return pos;
}

static int host_valid(const char *host)
{
    size_t n = 0u;

    if ((host == NULL) || (host[0] == '\0'))
    {
        return 0;
    }
    while (host[n] != '\0')
    {
        uint8_t c = (uint8_t)host[n];
        if ((c <= 0x20u) || (c >= 0x7Fu) || (c == (uint8_t)'"') ||
            (c == (uint8_t)'\\') || (c == (uint8_t)','))
        {
            return 0;
        }
        n++;
        if (n > 128u)
        {
            return 0;
        }
    }
    return 1;
}

size_t esp_at_build_cipstart_tcp(char *dst, size_t dst_cap, const char *host, uint16_t port)
{
    size_t pos = 0u;

    if ((dst == NULL) || (dst_cap == 0u) || (host_valid(host) == 0) || (port == 0u))
    {
        return 0u;
    }
    pos = append_str(dst, dst_cap, pos, "AT+CIPSTART=\"TCP\",\"");
    if (pos != 0u) { pos = append_str(dst, dst_cap, pos, host); }
    if (pos != 0u) { pos = append_str(dst, dst_cap, pos, "\","); }
    if (pos != 0u) { pos = append_u32(dst, dst_cap, pos, (uint32_t)port); }
    if (pos != 0u) { pos = append_str(dst, dst_cap, pos, "\r\n"); }
    if (pos == 0u)
    {
        dst[0] = '\0';
    }
    return pos;
}

size_t esp_at_build_cipsend(char *dst, size_t dst_cap, size_t len)
{
    size_t pos = 0u;

    if ((dst == NULL) || (dst_cap == 0u) || (len == 0u) || (len > ESP_AT_TX_MAX_LEN))
    {
        return 0u;
    }
    pos = append_str(dst, dst_cap, pos, "AT+CIPSEND=");
    if (pos != 0u) { pos = append_u32(dst, dst_cap, pos, (uint32_t)len); }
    if (pos != 0u) { pos = append_str(dst, dst_cap, pos, "\r\n"); }
    if (pos == 0u)
    {
        dst[0] = '\0';
    }
    return pos;
}

static void finish_cmd(esp_at_t *esp, esp_cmd_res_t res)
{
    esp_cmd_id_t cmd = esp->active_cmd;

#ifdef NET_TLS_DIAG
    /* 诊断构建：与响应行同序记录命令结束结果（只记编号与结果，不含任何口令）。 */
    esp_at_diag_res(cmd, res);
#endif

    esp->tx_state = ESP_TX_IDLE;
    esp->active_cmd = ESP_CMD_NONE;
    esp->pending_payload = NULL;
    esp->pending_payload_len = 0u;
    esp->already_connected = 0u;

    if (res == ESP_RES_OK)
    {
        esp->stats.cmd_ok++;
    }
    else if (res == ESP_RES_TIMEOUT)
    {
        esp->stats.cmd_timeouts++;
    }
    else if (res != ESP_RES_ABORTED)
    {
        esp->stats.cmd_fail++;
    }

    if ((cmd != ESP_CMD_NONE) && (esp->io.on_cmd_done != NULL))
    {
        esp->io.on_cmd_done(esp->io_ctx, cmd, res);
    }
}

static void emit_urc(esp_at_t *esp, esp_urc_t urc)
{
    if (esp->io.on_urc != NULL)
    {
        esp->io.on_urc(esp->io_ctx, urc);
    }
}

static void capture_gmr_line(esp_at_t *esp, const char *line)
{
    size_t i = 0u;

    if (line[0] == '\0')
    {
        return;
    }
    if ((esp->gmr_len > 0u) && (esp->gmr_len < ESP_AT_GMR_MAX))
    {
        esp->gmr_buf[esp->gmr_len++] = ';';
    }
    while ((line[i] != '\0') && (esp->gmr_len < ESP_AT_GMR_MAX))
    {
        esp->gmr_buf[esp->gmr_len++] = line[i++];
    }
    esp->gmr_buf[esp->gmr_len] = '\0';
}

/* 解析 +CIFSR:STAIP,"192.168.1.10" 提取引号内 IP 字符串。 */
static void capture_sta_ip(esp_at_t *esp, const char *line)
{
    static const char tag[] = "+CIFSR:STAIP,\"";
    size_t tag_len = sizeof(tag) - 1u;
    size_t i = 0u;

    if (strncmp(line, tag, tag_len) != 0)
    {
        return;
    }
    line += tag_len;
    while ((line[i] != '\0') && (line[i] != '"') && (i < ESP_AT_IP_MAX))
    {
        esp->sta_ip[i] = line[i];
        i++;
    }
    if (line[i] == '"')
    {
        esp->sta_ip[i] = '\0';
    }
    else
    {
        esp->sta_ip[0] = '\0';
    }
}

static void handle_text_line(esp_at_t *esp, const char *line)
{
    if (line[0] == '\0')
    {
        return;
    }

    esp->stats.rx_lines++;
    if (esp->io.on_line != NULL)
    {
        esp->io.on_line(esp->io_ctx, line);
    }

    /* 1) 优先处理异步 URC，无论当前是否在执行命令 */
    if (strcmp(line, "ready") == 0)
    {
        esp->wifi_connected = 0u;
        esp->wifi_got_ip = 0u;
        esp->tcp_connected = 0u;
        esp->sta_ip[0] = '\0';
        esp->stats.urc_ready++;
        emit_urc(esp, ESP_URC_READY);
        if (esp->tx_state != ESP_TX_IDLE)
        {
            finish_cmd(esp, ESP_RES_ABORTED);
        }
        return;
    }
    if (strcmp(line, "WIFI CONNECTED") == 0)
    {
        esp->wifi_connected = 1u;
        emit_urc(esp, ESP_URC_WIFI_CONNECTED);
        return;
    }
    if (strcmp(line, "WIFI GOT IP") == 0)
    {
        esp->wifi_connected = 1u;
        esp->wifi_got_ip = 1u;
        emit_urc(esp, ESP_URC_WIFI_GOT_IP);
        return;
    }
    if (strcmp(line, "WIFI DISCONNECT") == 0)
    {
        esp->wifi_connected = 0u;
        esp->wifi_got_ip = 0u;
        esp->tcp_connected = 0u;
        esp->sta_ip[0] = '\0';
        esp->stats.urc_wifi_disc++;
        emit_urc(esp, ESP_URC_WIFI_DISCONNECT);
        /* 断网撤销任何在途事务（等提示/等 SEND OK/建连），撤销待发指针并失效会话 */
        if (esp->tx_state != ESP_TX_IDLE)
        {
            finish_cmd(esp, ESP_RES_SEND_FAIL);
        }
        return;
    }
    if (strcmp(line, "CONNECT") == 0)
    {
        esp->tcp_connected = 1u;
        emit_urc(esp, ESP_URC_TCP_CONNECT);
        return;
    }
    if (strcmp(line, "CLOSED") == 0)
    {
        esp->tcp_connected = 0u;
        esp->stats.urc_tcp_closed++;
        emit_urc(esp, ESP_URC_TCP_CLOSED);
        /* 主动 CIPCLOSE 的 CLOSED 是其正常配对，保留等 OK 收尾；其余在途阶段一律撤销(W03) */
        if ((esp->tx_state != ESP_TX_IDLE) && (esp->active_cmd != ESP_CMD_CIPCLOSE))
        {
            finish_cmd(esp, ESP_RES_SEND_FAIL);
        }
        return;
    }
    if ((strncmp(line, "busy p", 6u) == 0) || (strncmp(line, "busy s", 6u) == 0))
    {
        esp->stats.urc_busy++;
        emit_urc(esp, ESP_URC_BUSY);
        return;
    }

    /* 2) 在途命令信息捕获与终态判定 */
    if (esp->tx_state == ESP_TX_IDLE)
    {
        return;
    }

    if (esp->tx_state == ESP_TX_WAIT_SEND_DONE)
    {
        if (strcmp(line, "SEND OK") == 0)
        {
            esp->stats.tx_data_frames++;
            esp->stats.tx_data_bytes += (uint32_t)esp->pending_payload_len;
            finish_cmd(esp, ESP_RES_OK);
        }
        else if (strcmp(line, "SEND FAIL") == 0)
        {
            finish_cmd(esp, ESP_RES_SEND_FAIL);
        }
        else if (strcmp(line, "ERROR") == 0)
        {
            finish_cmd(esp, ESP_RES_ERROR);
        }
        /* "Recv <n> bytes" 等回显行直接忽略 */
        return;
    }

    if (esp->tx_state == ESP_TX_WAIT_PROMPT)
    {
        if (strcmp(line, "ERROR") == 0)
        {
            finish_cmd(esp, ESP_RES_ERROR);
        }
        else if (strcmp(line, "FAIL") == 0)
        {
            finish_cmd(esp, ESP_RES_FAIL);
        }
        return;
    }

    /* ESP_TX_WAIT_OK */
    if (esp->active_cmd == ESP_CMD_CIPSTATUS)
    {
        if (strncmp(line, "STATUS:", 7u) == 0)
        {
            char c = line[7];
            if ((c >= '0') && (c <= '9') && (line[8] == '\0'))
            {
                esp->cip_status = (uint8_t)(c - '0');
                esp->cip_status_valid = 1u;
            }
        }
    }
    if (strcmp(line, "ALREADY CONNECTED") == 0)
    {
        /* 无法证明对端即本请求目标：仅记录冲突证据，绝不据此把未知连接标记为已连(W06) */
        esp->already_connected = 1u;
        return;
    }
    if (strcmp(line, "OK") == 0)
    {
        if (esp->active_cmd == ESP_CMD_CIPSTART)
        {
            esp->tcp_connected = 1u;
        }
        else if (esp->active_cmd == ESP_CMD_CIPCLOSE)
        {
            esp->tcp_connected = 0u;
        }
        finish_cmd(esp, ESP_RES_OK);
        return;
    }
    if (strcmp(line, "ERROR") == 0)
    {
        /* ALREADY CONNECTED + ERROR 表示已有其它连接，目标无法确认，按冲突失败处理(W06) */
        finish_cmd(esp, ESP_RES_ERROR);
        return;
    }
    if (strcmp(line, "FAIL") == 0)
    {
        finish_cmd(esp, ESP_RES_FAIL);
        return;
    }

    if (esp->active_cmd == ESP_CMD_GMR)
    {
        capture_gmr_line(esp, line);
    }
    else if (esp->active_cmd == ESP_CMD_CIFSR)
    {
        capture_sta_ip(esp, line);
    }
}

/* 解析 "+IPD," 之后到 ':' 之前的长度字段：默认 CIPDINFO=0，仅接受单连接、无附加信息的正十进制 1..2048。 */
static uint32_t parse_ipd_length(const char *head, uint8_t head_len)
{
    uint32_t val = 0u;
    uint8_t i = 0u;

    if (head_len == 0u)
    {
        return 0u;
    }
    /* 拒绝前导零（如 0 或 05）及非数字首字符 */
    if ((head[0] < '1') || (head[0] > '9'))
    {
        return 0u;
    }

    while (i < head_len)
    {
        char c = head[i];
        /* 任何非数字（含逗号附加字段 <len>,<ip>,<port>）一律视为非法头(W04) */
        if ((c < '0') || (c > '9'))
        {
            return 0u;
        }
        val = (val * 10u) + (uint32_t)(c - '0');
        if (val > ESP_AT_IPD_MAX_LEN)
        {
            return 0u;
        }
        i++;
    }
    return val;
}

static void handle_send_prompt(esp_at_t *esp)
{
    int rc;

    ESP_DIAG_TAG(">PROMPT");
    if ((esp->tx_state != ESP_TX_WAIT_PROMPT) ||
        (esp->pending_payload == NULL) || (esp->pending_payload_len == 0u))
    {
        ESP_DIAG_TAG(">PROMPT_IGN");
        return;
    }

    rc = esp->io.write(esp->io_ctx, esp->pending_payload, esp->pending_payload_len);
    ESP_DIAG_TAG((rc == 0) ? ">PW_OK" : ">PW_FAIL");
    if (rc != 0)
    {
        finish_cmd(esp, ESP_RES_SEND_FAIL);
        return;
    }
    esp->tx_state = ESP_TX_WAIT_SEND_DONE;
}

static void reset_text_line(esp_at_t *esp)
{
    esp->line_len = 0u;
    esp->line_overflow = 0u;
    esp->line_buf[0] = '\0';
    esp->ipd_match_pos = 0u;
}

static void push_line_char(esp_at_t *esp, char c)
{
    if (esp->line_len < ESP_AT_LINE_MAX)
    {
        esp->line_buf[esp->line_len++] = c;
        esp->line_buf[esp->line_len] = '\0';
    }
    else if (esp->line_overflow == 0u)
    {
        esp->line_overflow = 1u;
        esp->stats.line_truncated++;
    }
}

esp_err_t esp_at_init(esp_at_t *esp, const esp_at_io_t *io, void *io_ctx)
{
    if ((esp == NULL) || (io == NULL) || (io->write == NULL))
    {
        return ESP_ERR_PARAM;
    }
    (void)memset(esp, 0, sizeof(*esp));
    esp->io = *io;
    esp->io_ctx = io_ctx;
    esp->parse_state = ESP_PARSE_TEXT;
    esp->tx_state = ESP_TX_IDLE;
    esp->active_cmd = ESP_CMD_NONE;
    return ESP_OK;
}

void esp_at_reset_parser(esp_at_t *esp)
{
    if (esp == NULL)
    {
        return;
    }
    esp->parse_state = ESP_PARSE_TEXT;
    reset_text_line(esp);
    esp->ipd_head_len = 0u;
    esp->ipd_head[0] = '\0';
    esp->ipd_remaining = 0u;
    esp->ipd_deadline_ms = 0u;
    if (esp->tx_state != ESP_TX_IDLE)
    {
        finish_cmd(esp, ESP_RES_ABORTED);
    }
}

esp_err_t esp_at_set_passthrough(esp_at_t *esp, int enable)
{
    if (esp == NULL)
    {
        return ESP_ERR_PARAM;
    }
    if (enable != 0)
    {
        reset_text_line(esp);
        esp->ipd_remaining = 0u;
        esp->parse_state = ESP_PARSE_PASSTHROUGH;
    }
    else
    {
        esp->parse_state = ESP_PARSE_TEXT;
        reset_text_line(esp);
        esp->ipd_remaining = 0u;
    }
    return ESP_OK;
}

void esp_at_abort_cmd(esp_at_t *esp)
{
    if ((esp != NULL) && (esp->tx_state != ESP_TX_IDLE))
    {
        finish_cmd(esp, ESP_RES_ABORTED);
    }
}

int esp_at_is_busy(const esp_at_t *esp)
{
    if (esp == NULL)
    {
        return 0;
    }
    return (esp->tx_state != ESP_TX_IDLE) ? 1 : 0;
}

void esp_at_feed(esp_at_t *esp, const uint8_t *data, size_t len, uint32_t now_ms)
{
    size_t idx = 0u;

    if ((esp == NULL) || (data == NULL) || (len == 0u))
    {
        return;
    }

    esp->stats.rx_bytes += (uint32_t)len;

#ifdef NET_TLS_DIAG
    /* 诊断构建：命令在途时记录本批到达解析器的长度/发送态/剩余预算（X=已到期）。 */
    if (esp->tx_state != ESP_TX_IDLE)
    {
        char fb[28];
        size_t fp = 0u;
        int expired = lock_deadline_expired(now_ms, esp->cmd_deadline_ms);

        fb[fp++] = '>';
        fb[fp++] = 'F';
        fp = esp_diag_u32(fb, fp, sizeof(fb), (uint32_t)len);
        fb[fp++] = '/';
        fp = esp_diag_u32(fb, fp, sizeof(fb), (uint32_t)esp->tx_state);
        fb[fp++] = '/';
        if (expired != 0)
        {
            fb[fp++] = 'X';
            fb[fp] = '\0';
        }
        else
        {
            (void)esp_diag_u32(fb, fp, sizeof(fb), (uint32_t)(esp->cmd_deadline_ms - now_ms));
        }
        net_link_diag_ring(fb);
    }
#endif

    /* W05：先判到期再解释输入——截止点即到期；到期一律 TIMEOUT，隔离本批输入不解释 */
    if ((esp->tx_state != ESP_TX_IDLE) &&
        (lock_deadline_expired(now_ms, esp->cmd_deadline_ms) != 0))
    {
        ESP_DIAG_TAG(">FEXP");
        finish_cmd(esp, ESP_RES_TIMEOUT);
        return;
    }

    while (idx < len)
    {
        if (esp->parse_state == ESP_PARSE_DESYNC)
        {
            /* 失同步隔离：丢弃全部剩余字节，直到 reset_parser / 新实例重建会话(W04) */
            idx = len;
            break;
        }
        if (esp->parse_state == ESP_PARSE_PASSTHROUGH)
        {
            size_t chunk = len - idx;
            size_t consumed = chunk;
            if (esp->io.on_rx_data != NULL)
            {
                consumed = esp->io.on_rx_data(esp->io_ctx, &data[idx], chunk);
                if (consumed > chunk)
                {
                    consumed = chunk;
                }
            }
            esp->stats.rx_ipd_bytes += (uint32_t)chunk;
            esp->stats.rx_ipd_dropped += (uint32_t)(chunk - consumed);
            idx = len;
            break;
        }

        if (esp->parse_state == ESP_PARSE_IPD_DATA)
        {
            size_t avail = len - idx;
            size_t take = (avail < esp->ipd_remaining) ? avail : (size_t)esp->ipd_remaining;
            size_t consumed = take;

            if (esp->io.on_rx_data != NULL)
            {
                consumed = esp->io.on_rx_data(esp->io_ctx, &data[idx], take);
                if (consumed > take)
                {
                    consumed = take;
                }
            }
            esp->stats.rx_ipd_bytes += (uint32_t)take;
            esp->stats.rx_ipd_dropped += (uint32_t)(take - consumed);
            esp->ipd_remaining -= (uint32_t)take;
            esp->ipd_deadline_ms = now_ms + ESP_AT_IPD_TIMEOUT_MS; /* 有进展则刷新接收期限 */
            idx += take;

            if (esp->ipd_remaining == 0u)
            {
                esp->parse_state = ESP_PARSE_TEXT;
                reset_text_line(esp);
            }
            continue;
        }

#ifdef NET_TLS_DIAG
        if (esp->tx_state == ESP_TX_WAIT_PROMPT)
        {
            esp_diag_prompt_byte(data[idx], esp);
        }
#endif
        if (esp->parse_state == ESP_PARSE_IPD_HEAD)
        {
            uint8_t b = data[idx++];

            if (b == (uint8_t)':')
            {
                uint32_t ipd_len = parse_ipd_length(esp->ipd_head, esp->ipd_head_len);
                if (ipd_len == 0u)
                {
                    esp->stats.parse_errors++;
                    esp->parse_state = ESP_PARSE_DESYNC;  /* 非法头：隔离尾流，禁止文本解析(W04) */
                    ESP_DIAG_TAG(">BADIPD");
                    reset_text_line(esp);
                }
                else
                {
                    esp->stats.rx_ipd_frames++;
                    esp->ipd_remaining = ipd_len;
                    esp->ipd_deadline_ms = now_ms + ESP_AT_IPD_TIMEOUT_MS;
                    esp->parse_state = ESP_PARSE_IPD_DATA;
                }
            }
            else if ((b == (uint8_t)'\r') || (b == (uint8_t)'\n') ||
                     (esp->ipd_head_len >= ESP_AT_IPD_HEAD_MAX))
            {
                esp->stats.parse_errors++;
                esp->parse_state = ESP_PARSE_DESYNC;
                ESP_DIAG_TAG(">BADHDR");
                reset_text_line(esp);
            }
            else
            {
                esp->ipd_head[esp->ipd_head_len++] = (char)b;
                esp->ipd_head[esp->ipd_head_len] = '\0';
            }
            continue;
        }

        /* ESP_PARSE_TEXT */
        {
            uint8_t b = data[idx++];

            /* 处于等待发送提示符时，行首 '>' 立即触发发送原始负载。 */
#ifdef NET_TLS_DIAG
            if (b == (uint8_t)'>')
            {
                char gb[20];
                size_t gp = 0u;
                uint32_t gl = (uint32_t)esp->line_len;
                uint32_t gt = (uint32_t)esp->tx_state;
                gb[gp++] = '>';
                gb[gp++] = 'G';
                gb[gp++] = 'T';
                gb[gp++] = (char)('0' + (gl % 10u));
                gb[gp++] = '/';
                gb[gp++] = (char)('0' + (gt % 10u));
                gb[gp] = '\0';
                net_link_diag_ring(gb);
            }
#endif
            if ((esp->tx_state == ESP_TX_WAIT_PROMPT) && (esp->line_len == 0u) && (b == (uint8_t)'>'))
            {
                handle_send_prompt(esp);
                continue;
            }
            /* CIPSEND 的 "> " 提示符后常跟一个空格，行首空格直接略过。 */
            if ((esp->tx_state == ESP_TX_WAIT_SEND_DONE) && (esp->line_len == 0u) && (b == (uint8_t)' '))
            {
                continue;
            }

            if (b == (uint8_t)'\r')
            {
                continue;
            }
            if (b == (uint8_t)'\n')
            {
                if (esp->line_len > 0u)
                {
                    handle_text_line(esp, esp->line_buf);
                    reset_text_line(esp);
                }
                else
                {
                    esp->ipd_match_pos = 0u;
                }
                continue;
            }

            /*
             * 流式检测 "+IPD,"（即使前一段文本没有尾随 \r\n 也能触发）：
             * 若之前行内已有文本且后面紧贴 "+IPD,"，先结清前半截文本，再切入 IPD_HEAD。
             */
            if ((char)b == s_ipd_prefix[esp->ipd_match_pos])
            {
                esp->ipd_match_pos++;
                push_line_char(esp, (char)b);
                if (esp->ipd_match_pos == 5u)
                {
                    if (esp->line_len > 5u)
                    {
                        esp->line_buf[esp->line_len - 5u] = '\0';
                        handle_text_line(esp, esp->line_buf);
                    }
                    reset_text_line(esp);
                    esp->ipd_head_len = 0u;
                    esp->ipd_head[0] = '\0';
                    esp->ipd_deadline_ms = now_ms + ESP_AT_IPD_TIMEOUT_MS;
                    esp->parse_state = ESP_PARSE_IPD_HEAD;
                }
            }
            else
            {
                esp->ipd_match_pos = ((char)b == s_ipd_prefix[0]) ? 1u : 0u;
                push_line_char(esp, (char)b);
            }
        }
    }

    esp_at_tick(esp, now_ms);
}

void esp_at_tick(esp_at_t *esp, uint32_t now_ms)
{
    if (esp == NULL)
    {
        return;
    }
    /* W04：+IPD 头/载荷持续无进展 → 失同步隔离（即使当前无在途命令） */
    if (((esp->parse_state == ESP_PARSE_IPD_HEAD) || (esp->parse_state == ESP_PARSE_IPD_DATA)) &&
        (lock_deadline_expired(now_ms, esp->ipd_deadline_ms) != 0))
    {
        esp->stats.parse_errors++;
        esp->parse_state = ESP_PARSE_DESYNC;
        ESP_DIAG_TAG(">IPD_TO");
        reset_text_line(esp);
        esp->ipd_remaining = 0u;
    }

    if (esp->tx_state == ESP_TX_IDLE)
    {
        return;
    }
    if (lock_deadline_expired(now_ms, esp->cmd_deadline_ms) != 0)
    {
#ifdef NET_TLS_DIAG
        {
            char tb[28];
            size_t tp = 0u;
            tb[tp++] = '>';
            tb[tp++] = 'T';
            tb[tp++] = 'T';
            tp = esp_diag_u32(tb, tp, sizeof(tb), now_ms);
            net_link_diag_ring(tb);
        }
#endif
        finish_cmd(esp, ESP_RES_TIMEOUT);
    }
}

static esp_err_t start_simple_cmd(esp_at_t *esp, esp_cmd_id_t cmd,
                                  const uint8_t *buf, size_t len,
                                  esp_tx_state_t next_state,
                                  uint32_t now_ms, uint32_t timeout_ms)
{
    int rc;

    if ((esp == NULL) || (buf == NULL) || (len == 0u) || (timeout_ms == 0u))
    {
        return ESP_ERR_PARAM;
    }
    if (esp->parse_state == ESP_PARSE_PASSTHROUGH)
    {
        return ESP_ERR_STATE;
    }
    if (esp->tx_state != ESP_TX_IDLE)
    {
        return ESP_ERR_BUSY;
    }

    if (cmd == ESP_CMD_GMR)
    {
        esp->gmr_len = 0u;
        esp->gmr_buf[0] = '\0';
    }
    else if (cmd == ESP_CMD_CIFSR)
    {
        esp->sta_ip[0] = '\0';
    }
    else if (cmd == ESP_CMD_CIPSTATUS)
    {
        esp->cip_status = 0xFFu;
        esp->cip_status_valid = 0u;
    }

    esp->active_cmd = cmd;
    esp->tx_state = next_state;
    esp->cmd_deadline_ms = now_ms + timeout_ms;
    esp->already_connected = 0u;
    esp->stats.cmd_started++;
#ifdef NET_TLS_DIAG
    {
        char tb[24];
        size_t tp = 0u;
        uint32_t tv = (uint32_t)len;
        tb[tp++] = '>';
        tb[tp++] = 'T';
        tb[tp++] = 'X';
        tb[tp++] = (char)('0' + (((int)cmd / 10) % 10));
        tb[tp++] = (char)('0' + ((int)cmd % 10));
        tb[tp++] = ':';
        if (tv >= 1000u) { tb[tp++] = (char)('0' + ((tv / 1000u) % 10u)); }
        if (tv >= 100u) { tb[tp++] = (char)('0' + ((tv / 100u) % 10u)); }
        if (tv >= 10u) { tb[tp++] = (char)('0' + ((tv / 10u) % 10u)); }
        tb[tp++] = (char)('0' + (tv % 10u));
        tb[tp++] = '@';
        tb[tp] = '\0';
        tp = esp_diag_u32(tb, tp, sizeof(tb), now_ms);
        net_link_diag_ring(tb);
    }
#endif

    rc = esp->io.write(esp->io_ctx, buf, len);
    if (rc != 0)
    {
        esp->tx_state = ESP_TX_IDLE;
        esp->active_cmd = ESP_CMD_NONE;
        esp->pending_payload = NULL;
        esp->pending_payload_len = 0u;
        esp->stats.cmd_fail++;
        return ESP_ERR_IO;
    }
    return ESP_OK;
}

static esp_err_t start_literal(esp_at_t *esp, esp_cmd_id_t cmd, const char *lit,
                               uint32_t now_ms, uint32_t timeout_ms)
{
    return start_simple_cmd(esp, cmd, (const uint8_t *)lit, strlen(lit),
                            ESP_TX_WAIT_OK, now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_at(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_AT, "AT\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_ate0(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_ATE0, "ATE0\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_gmr(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_GMR, "AT+GMR\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cwmode_sta(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_CWMODE, "AT+CWMODE=1\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cipmux_single(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_CIPMUX, "AT+CIPMUX=0\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cipmode(esp_at_t *esp, int passthrough, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_CIPMODE,
                         (passthrough != 0) ? "AT+CIPMODE=1\r\n" : "AT+CIPMODE=0\r\n",
                         now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cipdinfo_off(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_CIPDINFO, "AT+CIPDINFO=0\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cifsr(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_CIFSR, "AT+CIFSR\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cwqap(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_CWQAP, "AT+CWQAP\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cipclose(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_CIPCLOSE, "AT+CIPCLOSE\r\n", now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cipstatus(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms)
{
    return start_literal(esp, ESP_CMD_CIPSTATUS, "AT+CIPSTATUS\r\n", now_ms, timeout_ms);
}

int esp_at_get_cip_status(const esp_at_t *esp)
{
    if ((esp == NULL) || (esp->cip_status_valid == 0u))
    {
        return -1;
    }
    return (int)esp->cip_status;
}

esp_err_t esp_at_cmd_cwjap(esp_at_t *esp, const char *ssid, const char *pwd,
                           uint32_t now_ms, uint32_t timeout_ms)
{
    char buf[ESP_AT_CMD_BUF_MAX];
    size_t len;
    esp_err_t err;

    len = esp_at_build_cwjap(buf, sizeof(buf), ssid, pwd);
    if (len == 0u)
    {
        secure_zero(buf, sizeof(buf));
        return ESP_ERR_PARAM;
    }
    err = start_simple_cmd(esp, ESP_CMD_CWJAP, (const uint8_t *)buf, len,
                           ESP_TX_WAIT_OK, now_ms, timeout_ms);
    secure_zero(buf, sizeof(buf));
    return err;
}

esp_err_t esp_at_cmd_cipstart_tcp(esp_at_t *esp, const char *host, uint16_t port,
                                  uint32_t now_ms, uint32_t timeout_ms)
{
    char buf[ESP_AT_CMD_BUF_MAX];
    size_t len;

    len = esp_at_build_cipstart_tcp(buf, sizeof(buf), host, port);
    if (len == 0u)
    {
        return ESP_ERR_PARAM;
    }
    /* 已有 TCP 会话时明确拒绝重复 tcp：禁止在未确认旧连接释放前向新目标发送(W06) */
    if ((esp == NULL) || (esp->tcp_connected != 0u))
    {
        return ESP_ERR_STATE;
    }
    return start_simple_cmd(esp, ESP_CMD_CIPSTART, (const uint8_t *)buf, len,
                            ESP_TX_WAIT_OK, now_ms, timeout_ms);
}

esp_err_t esp_at_cmd_cipsend(esp_at_t *esp, const uint8_t *data, size_t len,
                             uint32_t now_ms, uint32_t timeout_ms)
{
    char buf[32];
    size_t cmd_len;
    esp_err_t err;

    if ((esp == NULL) || (data == NULL) || (len == 0u) || (len > ESP_AT_TX_MAX_LEN))
    {
        return ESP_ERR_PARAM;
    }
    if (esp->parse_state == ESP_PARSE_PASSTHROUGH)
    {
        return ESP_ERR_STATE;
    }
    /* 发送入口要求已确认 TCP 会话(W03)：未确认连接绝不构造/写入载荷 */
    if (esp->tcp_connected == 0u)
    {
        return ESP_ERR_STATE;
    }
    if (esp->tx_state != ESP_TX_IDLE)
    {
        return ESP_ERR_BUSY;
    }

    cmd_len = esp_at_build_cipsend(buf, sizeof(buf), len);
    if (cmd_len == 0u)
    {
        return ESP_ERR_PARAM;
    }
#ifdef NET_TLS_DIAG
    s_diag_prompt_n = 0u;
#endif
    esp->pending_payload = data;
    esp->pending_payload_len = len;
    err = start_simple_cmd(esp, ESP_CMD_CIPSEND, (const uint8_t *)buf, cmd_len,
                           ESP_TX_WAIT_PROMPT, now_ms, timeout_ms);
    if (err != ESP_OK)
    {
        esp->pending_payload = NULL;
        esp->pending_payload_len = 0u;
    }
    return err;
}

esp_err_t esp_at_cmd_raw(esp_at_t *esp, const char *cmd, uint32_t now_ms, uint32_t timeout_ms)
{
    char buf[ESP_AT_CMD_BUF_MAX];
    size_t pos = 0u;

    if ((cmd == NULL) || (cmd[0] == '\0'))
    {
        return ESP_ERR_PARAM;
    }
    pos = append_str(buf, sizeof(buf), pos, cmd);
    if (pos != 0u)
    {
        pos = append_str(buf, sizeof(buf), pos, "\r\n");
    }
    if (pos == 0u)
    {
        return ESP_ERR_OVERFLOW;
    }
    return start_simple_cmd(esp, ESP_CMD_RAW, (const uint8_t *)buf, pos,
                            ESP_TX_WAIT_OK, now_ms, timeout_ms);
}
