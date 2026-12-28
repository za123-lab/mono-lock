/*
 * wifi_setup_at.c —— 手机配网 AP 模式 AT 事务引擎实现。说明见 wifi_setup_at.h。
 *
 * 风格遵循本工程纯 C 约定：变量声明置于块首、使用块注释、C89/ARMCC5 可编译、无动态分配。
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "wifi_setup_at.h"
#include "lock_deadline.h"

static const char s_ipd_prefix[5] = {'+', 'I', 'P', 'D', ','};

/* 防优化清零敏感栈缓冲。 */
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

int wifi_setup_at_escape(const char *src, char *dst, size_t dst_cap, size_t *out_len)
{
    size_t pos = 0u;

    if ((src == NULL) || (dst == NULL) || (dst_cap == 0u))
    {
        return WSA_ERR_PARAM;
    }
    while (*src != '\0')
    {
        uint8_t c = (uint8_t)(*src);
        if ((c < 0x20u) || (c == 0x7Fu))
        {
            dst[0] = '\0';
            return WSA_ERR_PARAM;
        }
        if ((c == (uint8_t)'\\') || (c == (uint8_t)'"') || (c == (uint8_t)','))
        {
            if ((pos + 2u) >= dst_cap)
            {
                dst[0] = '\0';
                return WSA_ERR_OVERFLOW;
            }
            dst[pos++] = '\\';
            dst[pos++] = (char)c;
        }
        else
        {
            if ((pos + 1u) >= dst_cap)
            {
                dst[0] = '\0';
                return WSA_ERR_OVERFLOW;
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
    return WSA_OK;
}

static void finish_cmd(wifi_setup_at_t *at, int ok)
{
    at->tx_state = WSA_TX_IDLE;
    at->pending_payload = NULL;
    at->pending_payload_len = 0u;
    at->pending_link = 0u;
    if (ok != 0)
    {
        at->stats.cmd_ok++;
    }
    else
    {
        at->stats.cmd_fail++;
    }
    if (at->io.on_cmd_done != NULL)
    {
        at->io.on_cmd_done(at->io_ctx, ok);
    }
}

static void reset_text_line(wifi_setup_at_t *at)
{
    at->line_len = 0u;
    at->line_overflow = 0u;
    at->line_buf[0] = '\0';
    at->ipd_match_pos = 0u;
}

static void push_line_char(wifi_setup_at_t *at, char c)
{
    if (at->line_len < WSA_LINE_MAX)
    {
        at->line_buf[at->line_len++] = c;
        at->line_buf[at->line_len] = '\0';
    }
    else if (at->line_overflow == 0u)
    {
        at->line_overflow = 1u;
        at->stats.line_truncated++;
    }
}

/* 解析 "+IPD,<id>,<len>:" 的头部（不含前缀），仅接受两段十进制、长度 1..2048、连接号 0..4。 */
static int parse_ipd_head(const char *head, uint8_t head_len, uint8_t *out_id, uint32_t *out_len)
{
    uint8_t i = 0u;
    uint8_t comma = 0xFFu;
    uint32_t id = 0u;
    uint32_t len = 0u;
    uint8_t id_digits = 0u;
    uint8_t len_digits = 0u;

    if ((head_len == 0u) || (out_id == NULL) || (out_len == NULL))
    {
        return 0;
    }
    for (i = 0u; i < head_len; i++)
    {
        if (head[i] == ',')
        {
            comma = i;
            break;
        }
    }
    if ((comma == 0xFFu) || (comma == 0u) || ((uint8_t)(comma + 1u) >= head_len))
    {
        return 0;
    }
    /* id 段 */
    for (i = 0u; i < comma; i++)
    {
        if ((head[i] < '0') || (head[i] > '9'))
        {
            return 0;
        }
        id = (id * 10u) + (uint32_t)(head[i] - '0');
        id_digits++;
        if (id > 4u)
        {
            return 0;
        }
    }
    if (id_digits == 0u)
    {
        return 0;
    }
    /* len 段：拒绝前导零与非数字 */
    if ((head[comma + 1u] < '1') || (head[comma + 1u] > '9'))
    {
        return 0;
    }
    for (i = (uint8_t)(comma + 1u); i < head_len; i++)
    {
        if ((head[i] < '0') || (head[i] > '9'))
        {
            return 0;
        }
        len = (len * 10u) + (uint32_t)(head[i] - '0');
        len_digits++;
        if (len > WSA_IPD_MAX_LEN)
        {
            return 0;
        }
    }
    if (len_digits == 0u)
    {
        return 0;
    }
    *out_id = (uint8_t)id;
    *out_len = len;
    return 1;
}

static void handle_text_line(wifi_setup_at_t *at, const char *line)
{
    if (line[0] == '\0')
    {
        return;
    }
    at->stats.rx_lines++;
    /* 先无条件上报，供上层捕获 +CIFSR / +CWSAP_CUR / +CIPAP_CUR / <id>,CONNECT / <id>,CLOSED 等。 */
    if (at->io.on_line != NULL)
    {
        at->io.on_line(at->io_ctx, line);
    }

    if (at->tx_state == WSA_TX_WAIT_SEND_DONE)
    {
        if (strcmp(line, "SEND OK") == 0)
        {
            finish_cmd(at, 1);
        }
        else if ((strcmp(line, "SEND FAIL") == 0) || (strcmp(line, "ERROR") == 0) ||
                 (strcmp(line, "FAIL") == 0))
        {
            finish_cmd(at, 0);
        }
        /* 其他（如 "Recv N bytes"）忽略 */
        return;
    }

    if (at->tx_state == WSA_TX_WAIT_PROMPT)
    {
        if ((strcmp(line, "ERROR") == 0) || (strcmp(line, "FAIL") == 0))
        {
            finish_cmd(at, 0);
        }
        return;
    }

    if (at->tx_state == WSA_TX_WAIT_OK)
    {
        if (strcmp(line, "OK") == 0)
        {
            finish_cmd(at, 1);
        }
        else if ((strcmp(line, "ERROR") == 0) || (strcmp(line, "FAIL") == 0))
        {
            finish_cmd(at, 0);
        }
        /* 其余为数据/回显行，已上报 on_line，继续等待终态 */
        return;
    }
    /* IDLE：普通 URC/事件行已上报 on_line，此处无事可做。 */
}

static void handle_send_prompt(wifi_setup_at_t *at)
{
    int rc;

    if ((at->tx_state != WSA_TX_WAIT_PROMPT) ||
        (at->pending_payload == NULL) || (at->pending_payload_len == 0u))
    {
        return;
    }
    rc = at->io.write(at->io_ctx, at->pending_payload, at->pending_payload_len);
    if (rc != 0)
    {
        finish_cmd(at, 0);
        return;
    }
    at->tx_state = WSA_TX_WAIT_SEND_DONE;
}

int wifi_setup_at_init(wifi_setup_at_t *at, const wsa_io_t *io, void *io_ctx)
{
    if ((at == NULL) || (io == NULL) || (io->write == NULL))
    {
        return WSA_ERR_PARAM;
    }
    (void)memset(at, 0, sizeof(*at));
    at->io = *io;
    at->io_ctx = io_ctx;
    at->parse_state = WSA_PARSE_TEXT;
    at->tx_state = WSA_TX_IDLE;
    return WSA_OK;
}

void wifi_setup_at_reset_parser(wifi_setup_at_t *at)
{
    if (at == NULL)
    {
        return;
    }
    at->parse_state = WSA_PARSE_TEXT;
    reset_text_line(at);
    at->ipd_head_len = 0u;
    at->ipd_head[0] = '\0';
    at->ipd_remaining = 0u;
    at->ipd_deadline_ms = 0u;
    if (at->tx_state != WSA_TX_IDLE)
    {
        finish_cmd(at, 0);
    }
}

int wifi_setup_at_is_busy(const wifi_setup_at_t *at)
{
    if (at == NULL)
    {
        return 0;
    }
    return (at->tx_state != WSA_TX_IDLE) ? 1 : 0;
}

void wifi_setup_at_abort(wifi_setup_at_t *at)
{
    if ((at != NULL) && (at->tx_state != WSA_TX_IDLE))
    {
        finish_cmd(at, 0);
    }
}

void wifi_setup_at_feed(wifi_setup_at_t *at, const uint8_t *data, size_t len, uint32_t now_ms)
{
    size_t idx = 0u;

    if ((at == NULL) || (data == NULL) || (len == 0u))
    {
        return;
    }

    if ((at->tx_state != WSA_TX_IDLE) &&
        (lock_deadline_expired(now_ms, at->cmd_deadline_ms) != 0))
    {
        finish_cmd(at, 0);
        return;
    }

    while (idx < len)
    {
        if (at->parse_state == WSA_PARSE_DESYNC)
        {
            idx = len;
            break;
        }

        if (at->parse_state == WSA_PARSE_IPD_DATA)
        {
            size_t avail = len - idx;
            size_t take = (avail < at->ipd_remaining) ? avail : (size_t)at->ipd_remaining;
            size_t consumed = take;

            if (at->io.on_ipd != NULL)
            {
                consumed = at->io.on_ipd(at->io_ctx, at->ipd_link_id, &data[idx], take);
                if (consumed > take)
                {
                    consumed = take;
                }
            }
            at->stats.rx_ipd_bytes += (uint32_t)take;
            at->stats.rx_ipd_dropped += (uint32_t)(take - consumed);
            at->ipd_remaining -= (uint32_t)take;
            at->ipd_deadline_ms = now_ms + WSA_IPD_TIMEOUT_MS;
            idx += take;

            if (at->ipd_remaining == 0u)
            {
                at->parse_state = WSA_PARSE_TEXT;
                reset_text_line(at);
            }
            continue;
        }

        if (at->parse_state == WSA_PARSE_IPD_HEAD)
        {
            uint8_t b = data[idx++];

            if (b == (uint8_t)':')
            {
                uint8_t id = 0u;
                uint32_t ipd_len = 0u;
                if (parse_ipd_head(at->ipd_head, at->ipd_head_len, &id, &ipd_len) == 0)
                {
                    at->stats.parse_errors++;
                    at->parse_state = WSA_PARSE_DESYNC;
                    reset_text_line(at);
                }
                else
                {
                    at->stats.rx_ipd_frames++;
                    at->ipd_link_id = id;
                    at->ipd_remaining = ipd_len;
                    at->ipd_deadline_ms = now_ms + WSA_IPD_TIMEOUT_MS;
                    at->parse_state = WSA_PARSE_IPD_DATA;
                }
            }
            else if ((b == (uint8_t)'\r') || (b == (uint8_t)'\n') ||
                     (at->ipd_head_len >= WSA_IPD_HEAD_MAX))
            {
                at->stats.parse_errors++;
                at->parse_state = WSA_PARSE_DESYNC;
                reset_text_line(at);
            }
            else
            {
                at->ipd_head[at->ipd_head_len++] = (char)b;
                at->ipd_head[at->ipd_head_len] = '\0';
            }
            continue;
        }

        /* WSA_PARSE_TEXT */
        {
            uint8_t b = data[idx++];

            if ((at->tx_state == WSA_TX_WAIT_PROMPT) && (at->line_len == 0u) && (b == (uint8_t)'>'))
            {
                handle_send_prompt(at);
                continue;
            }
            if ((at->tx_state == WSA_TX_WAIT_SEND_DONE) && (at->line_len == 0u) && (b == (uint8_t)' '))
            {
                continue;
            }
            if (b == (uint8_t)'\r')
            {
                continue;
            }
            if (b == (uint8_t)'\n')
            {
                if (at->line_len > 0u)
                {
                    handle_text_line(at, at->line_buf);
                    reset_text_line(at);
                }
                else
                {
                    at->ipd_match_pos = 0u;
                }
                continue;
            }

            if ((char)b == s_ipd_prefix[at->ipd_match_pos])
            {
                at->ipd_match_pos++;
                push_line_char(at, (char)b);
                if (at->ipd_match_pos == 5u)
                {
                    if (at->line_len > 5u)
                    {
                        at->line_buf[at->line_len - 5u] = '\0';
                        handle_text_line(at, at->line_buf);
                    }
                    reset_text_line(at);
                    at->ipd_head_len = 0u;
                    at->ipd_head[0] = '\0';
                    at->ipd_deadline_ms = now_ms + WSA_IPD_TIMEOUT_MS;
                    at->parse_state = WSA_PARSE_IPD_HEAD;
                }
            }
            else
            {
                at->ipd_match_pos = ((char)b == s_ipd_prefix[0]) ? 1u : 0u;
                push_line_char(at, (char)b);
            }
        }
    }

    wifi_setup_at_tick(at, now_ms);
}

void wifi_setup_at_tick(wifi_setup_at_t *at, uint32_t now_ms)
{
    if (at == NULL)
    {
        return;
    }
    if (((at->parse_state == WSA_PARSE_IPD_HEAD) || (at->parse_state == WSA_PARSE_IPD_DATA)) &&
        (lock_deadline_expired(now_ms, at->ipd_deadline_ms) != 0))
    {
        at->stats.parse_errors++;
        at->parse_state = WSA_PARSE_DESYNC;
        reset_text_line(at);
        at->ipd_remaining = 0u;
    }

    if (at->tx_state == WSA_TX_IDLE)
    {
        return;
    }
    if (lock_deadline_expired(now_ms, at->cmd_deadline_ms) != 0)
    {
        finish_cmd(at, 0);
    }
}

static int start_tx(wifi_setup_at_t *at, const uint8_t *buf, size_t len,
                    wsa_tx_state_t next, uint32_t now_ms, uint32_t timeout_ms)
{
    int rc;

    if ((at == NULL) || (buf == NULL) || (len == 0u) || (timeout_ms == 0u))
    {
        return WSA_ERR_PARAM;
    }
    if (at->parse_state == WSA_PARSE_DESYNC)
    {
        return WSA_ERR_STATE;
    }
    if (at->tx_state != WSA_TX_IDLE)
    {
        return WSA_ERR_BUSY;
    }
    at->tx_state = next;
    at->cmd_deadline_ms = now_ms + timeout_ms;
    rc = at->io.write(at->io_ctx, buf, len);
    if (rc != 0)
    {
        at->tx_state = WSA_TX_IDLE;
        at->pending_payload = NULL;
        at->pending_payload_len = 0u;
        return WSA_ERR_IO;
    }
    return WSA_OK;
}

int wifi_setup_at_exec(wifi_setup_at_t *at, const char *cmd, uint32_t now_ms, uint32_t timeout_ms)
{
    char buf[WSA_CMD_BUF_MAX];
    size_t pos = 0u;

    if ((at == NULL) || (cmd == NULL) || (cmd[0] == '\0'))
    {
        return WSA_ERR_PARAM;
    }
    pos = append_str(buf, sizeof(buf), pos, cmd);
    if (pos != 0u)
    {
        pos = append_str(buf, sizeof(buf), pos, "\r\n");
    }
    if (pos == 0u)
    {
        return WSA_ERR_OVERFLOW;
    }
    return start_tx(at, (const uint8_t *)buf, pos, WSA_TX_WAIT_OK, now_ms, timeout_ms);
}

int wifi_setup_at_cwjap(wifi_setup_at_t *at, int use_def, const char *ssid, const char *pwd,
                        uint32_t now_ms, uint32_t timeout_ms)
{
    static char esc_ssid[96];
    static char esc_pwd[160];
    char buf[WSA_CMD_BUF_MAX];
    size_t ssid_len = 0u;
    size_t pwd_len = 0u;
    size_t pos = 0u;
    int err;

    if ((at == NULL) || (ssid == NULL) || (pwd == NULL) || (ssid[0] == '\0'))
    {
        return WSA_ERR_PARAM;
    }
    if (wifi_setup_at_escape(ssid, esc_ssid, sizeof(esc_ssid), &ssid_len) != WSA_OK)
    {
        secure_zero(esc_ssid, sizeof(esc_ssid));
        return WSA_ERR_PARAM;
    }
    if (wifi_setup_at_escape(pwd, esc_pwd, sizeof(esc_pwd), &pwd_len) != WSA_OK)
    {
        secure_zero(esc_ssid, sizeof(esc_ssid));
        secure_zero(esc_pwd, sizeof(esc_pwd));
        return WSA_ERR_PARAM;
    }
    (void)ssid_len;
    (void)pwd_len;

    pos = append_str(buf, sizeof(buf), pos, (use_def != 0) ? "AT+CWJAP_DEF=\"" : "AT+CWJAP_CUR=\"");
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, esc_ssid); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, "\",\""); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, esc_pwd); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, "\"\r\n"); }

    secure_zero(esc_ssid, sizeof(esc_ssid));
    secure_zero(esc_pwd, sizeof(esc_pwd));
    if (pos == 0u)
    {
        secure_zero(buf, sizeof(buf));
        return WSA_ERR_OVERFLOW;
    }
    err = start_tx(at, (const uint8_t *)buf, pos, WSA_TX_WAIT_OK, now_ms, timeout_ms);
    secure_zero(buf, sizeof(buf));
    return err;
}

int wifi_setup_at_cwsap_ex(wifi_setup_at_t *at, int use_def, const char *ssid, const char *pwd,
                           int ch, int ecn, uint32_t now_ms, uint32_t timeout_ms)
{
    static char esc_ssid[96];
    static char esc_pwd[160];
    char buf[WSA_CMD_BUF_MAX];
    size_t ssid_len = 0u;
    size_t pwd_len = 0u;
    size_t pos = 0u;
    int err;

    if ((at == NULL) || (ssid == NULL) || (pwd == NULL) || (ssid[0] == '\0'))
    {
        return WSA_ERR_PARAM;
    }
    if (wifi_setup_at_escape(ssid, esc_ssid, sizeof(esc_ssid), &ssid_len) != WSA_OK)
    {
        secure_zero(esc_ssid, sizeof(esc_ssid));
        return WSA_ERR_PARAM;
    }
    if (wifi_setup_at_escape(pwd, esc_pwd, sizeof(esc_pwd), &pwd_len) != WSA_OK)
    {
        secure_zero(esc_ssid, sizeof(esc_ssid));
        secure_zero(esc_pwd, sizeof(esc_pwd));
        return WSA_ERR_PARAM;
    }
    (void)ssid_len;
    (void)pwd_len;

    pos = append_str(buf, sizeof(buf), pos, (use_def != 0) ? "AT+CWSAP_DEF=\"" : "AT+CWSAP_CUR=\"");
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, esc_ssid); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, "\",\""); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, esc_pwd); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, "\","); }
    if (pos != 0u) { pos = append_u32(buf, sizeof(buf), pos, (uint32_t)ch); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, ","); }
    if (pos != 0u) { pos = append_u32(buf, sizeof(buf), pos, (uint32_t)ecn); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, "\r\n"); }

    secure_zero(esc_ssid, sizeof(esc_ssid));
    secure_zero(esc_pwd, sizeof(esc_pwd));
    if (pos == 0u)
    {
        secure_zero(buf, sizeof(buf));
        return WSA_ERR_OVERFLOW;
    }
    err = start_tx(at, (const uint8_t *)buf, pos, WSA_TX_WAIT_OK, now_ms, timeout_ms);
    secure_zero(buf, sizeof(buf));
    return err;
}

int wifi_setup_at_cwsap(wifi_setup_at_t *at, const char *ssid, const char *pwd,
                        int ch, int ecn, uint32_t now_ms, uint32_t timeout_ms)
{
    return wifi_setup_at_cwsap_ex(at, 0, ssid, pwd, ch, ecn, now_ms, timeout_ms);
}

int wifi_setup_at_send(wifi_setup_at_t *at, uint8_t link_id, const uint8_t *data, size_t len,
                       uint32_t now_ms, uint32_t timeout_ms)
{
    char buf[48];
    size_t pos = 0u;
    int err;

    if ((at == NULL) || (data == NULL) || (len == 0u) || (len > WSA_IPD_MAX_LEN))
    {
        return WSA_ERR_PARAM;
    }
    pos = append_str(buf, sizeof(buf), pos, "AT+CIPSEND=");
    if (pos != 0u) { pos = append_u32(buf, sizeof(buf), pos, (uint32_t)link_id); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, ","); }
    if (pos != 0u) { pos = append_u32(buf, sizeof(buf), pos, (uint32_t)len); }
    if (pos != 0u) { pos = append_str(buf, sizeof(buf), pos, "\r\n"); }
    if (pos == 0u)
    {
        return WSA_ERR_OVERFLOW;
    }
    at->pending_payload = data;
    at->pending_payload_len = len;
    at->pending_link = link_id;
    err = start_tx(at, (const uint8_t *)buf, pos, WSA_TX_WAIT_PROMPT, now_ms, timeout_ms);
    if (err != WSA_OK)
    {
        at->pending_payload = NULL;
        at->pending_payload_len = 0u;
    }
    return err;
}
