#ifdef M2_ESP
/*
 * M2/N1 ESP-01 单件验证控制台实现（仅 M2_ESP 构建路径被 Input 任务调用）。说明见 m2_esp.h。
 * 整个文件受 M2_ESP 宏保护：默认构建为空翻译单元，不引用 USART3/esp_at 符号。
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "h1_io.h"
#include "bsp_usart3.h"
#include "esp_at.h"
#include "lock_deadline.h"
#include "m2_esp.h"

volatile uint32_t g_m2_esp_init_done;
volatile uint32_t g_m2_esp_cmds;
volatile uint32_t g_m2_esp_bin_pass;
volatile uint32_t g_m2_esp_bin_fail;
volatile uint32_t g_m2_esp_last_res;
volatile uint32_t g_m2_esp_out_dropped;

#define M2_ESP_INIT_LOOP         20u    /* 启动约 200 ms 后初始化 USART3 */
#define M2_ESP_CMD_MAX           160u   /* 串口助手单行输入上限 */
#define M2_ESP_LINE_MAX          256u   /* 单行诊断输出上限 */
#define M2_ESP_OUT_Q_LEN         6u     /* 异步诊断输出环形队列槽数 */
#define M2_ESP_RX_CHUNK          256u   /* 每 10 ms 周期从 USART3 抽干的块大小 */
#define M2_ESP_BIN_MAX           1024u  /* bin 回声测试最大载荷 */
#define M2_ESP_BIN_DEFAULT       256u
#define M2_ESP_BIN_TIMEOUT_MS    5000u

#define M2_ESP_TMO_SHORT_MS      2000u
#define M2_ESP_TMO_TCP_MS        8000u
#define M2_ESP_TMO_JOIN_MS       15000u
#define M2_ESP_TMO_SEND_MS       5000u

/* ---------------- 静态缓冲与状态 ---------------- */

static esp_at_t  s_esp;
static uint8_t   s_rx_tmp[M2_ESP_RX_CHUNK];
static uint8_t   s_tx_payload[M2_ESP_BIN_MAX];

static char      s_cmd_buf[M2_ESP_CMD_MAX];
static uint16_t  s_cmd_len;
static uint8_t   s_cmd_overflow;

/* 诊断行队列：与 1000 ms 心跳错开，避免 USART1 TX DMA 忙时丢输出。 */
static char      s_out_q[M2_ESP_OUT_Q_LEN][M2_ESP_LINE_MAX];
static uint16_t  s_out_len[M2_ESP_OUT_Q_LEN];
static uint8_t   s_out_head;
static uint8_t   s_out_tail;

/* 自动初始化序列状态（init 命令触发）。 */
static uint8_t   s_init_seq_step; /* 0=未运行, 1..7 依次执行 AT..CIPDINFO */
static uint8_t   s_init_seq_next; /* 1=上一步已完成，下一 tick 发起下一步 */

/* 二进制回声比对状态（bin 命令触发）。 */
static uint8_t   s_bin_active;
static uint16_t  s_bin_expected_len;
static uint16_t  s_bin_matched;
static uint16_t  s_bin_mismatch_cnt;
static uint16_t  s_bin_first_bad_off;
static uint16_t  s_bin_extra;        /* 超出期望长度的多余回声字节数 */
static uint8_t   s_bin_echo_done;    /* 回声字节已收齐 */
static uint8_t   s_bin_send_ok;      /* CIPSEND 的 SEND OK 已确认（本地发送完成，可能先于 +IPD 回声到达） */
static uint32_t  s_bin_ovf0;         /* 本轮起始 RX 覆盖计数快照 */
static uint32_t  s_bin_ore0;         /* 本轮起始 RX ORE 计数快照 */
static uint32_t  s_bin_start_ms;
static uint32_t  s_bin_deadline_ms;
static uint32_t  s_last_now_ms;

/* ATE0 确认：仅确认后才允许 join 发送明文口令(S05)。 */
static uint8_t   s_ate0_ok;

/* ---------------- 无 stdio 轻量行格式化 ---------------- */

typedef struct
{
    char  *buf;
    size_t cap;
    size_t pos;
} esp_ln_t;

static void ln_init(esp_ln_t *l, char *buf, size_t cap)
{
    l->buf = buf;
    l->cap = cap;
    l->pos = 0u;
    if ((buf != NULL) && (cap > 0u))
    {
        buf[0] = '\0';
    }
}

static void ln_ch(esp_ln_t *l, char c)
{
    if ((l->buf != NULL) && ((l->pos + 1u) < l->cap))
    {
        l->buf[l->pos] = c;
        l->buf[l->pos + 1u] = '\0';
    }
    l->pos++;
}

static void ln_str(esp_ln_t *l, const char *s)
{
    if (s == NULL)
    {
        return;
    }
    while (*s != '\0')
    {
        ln_ch(l, *s++);
    }
}

static void ln_u32(esp_ln_t *l, uint32_t v)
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
        ln_ch(l, tmp[--n]);
    }
}

static void out_enqueue(const char *line)
{
    uint8_t next = (uint8_t)((s_out_head + 1u) % M2_ESP_OUT_Q_LEN);
    size_t len;

    if ((line == NULL) || (next == s_out_tail))
    {
        g_m2_esp_out_dropped++;
        return;
    }
    len = strlen(line);
    if ((len + 2u) >= M2_ESP_LINE_MAX)
    {
        len = M2_ESP_LINE_MAX - 3u;
    }
    (void)memcpy(s_out_q[s_out_head], line, len);
    s_out_q[s_out_head][len] = '\r';
    s_out_q[s_out_head][len + 1u] = '\n';
    s_out_q[s_out_head][len + 2u] = '\0';
    s_out_len[s_out_head] = (uint16_t)(len + 2u);
    s_out_head = next;
}

static void out_flush_one(void)
{
    if (s_out_tail == s_out_head)
    {
        return;
    }
    if (bsp_uart1_send_heartbeat((const uint8_t *)s_out_q[s_out_tail],
                                 (uint32_t)s_out_len[s_out_tail]) == BSP_UART1_TX_ACCEPTED)
    {
        s_out_tail = (uint8_t)((s_out_tail + 1u) % M2_ESP_OUT_Q_LEN);
    }
}

static void clear_cmd_buf(void)
{
    volatile uint8_t *p = (volatile uint8_t *)s_cmd_buf;
    size_t i;
    for (i = 0u; i < sizeof(s_cmd_buf); i++)
    {
        p[i] = 0u;
    }
    s_cmd_len = 0u;
    s_cmd_overflow = 0u;
}

static const char *cmd_name(esp_cmd_id_t cmd)
{
    switch (cmd)
    {
        case ESP_CMD_AT:       return "AT";
        case ESP_CMD_ATE0:     return "ATE0";
        case ESP_CMD_GMR:      return "GMR";
        case ESP_CMD_CWMODE:   return "CWMODE";
        case ESP_CMD_CIPMUX:   return "CIPMUX";
        case ESP_CMD_CIPMODE:  return "CIPMODE";
        case ESP_CMD_CIPDINFO: return "CIPDINFO";
        case ESP_CMD_CWJAP:    return "CWJAP";
        case ESP_CMD_CWQAP:    return "CWQAP";
        case ESP_CMD_CIFSR:    return "CIFSR";
        case ESP_CMD_CIPSTART: return "CIPSTART";
        case ESP_CMD_CIPCLOSE: return "CIPCLOSE";
        case ESP_CMD_CIPSEND:  return "CIPSEND";
        case ESP_CMD_RAW:      return "RAW";
        default:               return "NONE";
    }
}

static const char *res_name(esp_cmd_res_t res)
{
    switch (res)
    {
        case ESP_RES_OK:        return "OK";
        case ESP_RES_ERROR:     return "ERROR";
        case ESP_RES_FAIL:      return "FAIL";
        case ESP_RES_SEND_FAIL: return "SEND_FAIL";
        case ESP_RES_TIMEOUT:   return "TIMEOUT";
        case ESP_RES_ABORTED:   return "ABORTED";
        default:                return "UNK";
    }
}

/* ---------------- 发送事务准入与二进制回声结算 ---------------- */

/* 只有既无在途 AT 命令、无 TX DMA、无未结算回声、无 init 序列时才接纳新的发送事务。 */
static int esp_send_idle(void)
{
    return ((esp_at_is_busy(&s_esp) == 0) && (s_bin_active == 0u) &&
            (s_init_seq_step == 0u) && (bsp_usart3_tx_busy() == 0)) ? 1 : 0;
}

/* 唯一结算点：只有在 SEND OK + 精确长度 + 无错字节 + 无超额 + 无新线路错误时才记通过。 */
static void settle_bin(esp_cmd_res_t res)
{
    char msg[M2_ESP_LINE_MAX];
    esp_ln_t l;
    uint32_t elapsed;

    if (s_bin_active == 0u)
    {
        return;
    }
    s_bin_active = 0u;
    elapsed = s_last_now_ms - s_bin_start_ms;
    ln_init(&l, msg, sizeof(msg));
    if ((res == ESP_RES_OK) && (s_bin_echo_done != 0u) &&
        (s_bin_matched == s_bin_expected_len) && (s_bin_mismatch_cnt == 0u) &&
        (s_bin_extra == 0u) &&
        (g_esp_rx_overflow == s_bin_ovf0) && (g_esp_rx_ore == s_bin_ore0))
    {
        g_m2_esp_bin_pass++;
        ln_str(&l, "ESP BIN OK len=");
        ln_u32(&l, (uint32_t)s_bin_expected_len);
        ln_str(&l, " ms=");
        ln_u32(&l, elapsed);
        ln_str(&l, " ovf=");
        ln_u32(&l, g_esp_rx_overflow);
        ln_str(&l, " ore=");
        ln_u32(&l, g_esp_rx_ore);
    }
    else
    {
        g_m2_esp_bin_fail++;
        ln_str(&l, "ESP BIN FAIL len=");
        ln_u32(&l, (uint32_t)s_bin_expected_len);
        ln_str(&l, " got=");
        ln_u32(&l, (uint32_t)s_bin_matched);
        ln_str(&l, " bad=");
        ln_u32(&l, (uint32_t)s_bin_mismatch_cnt);
        ln_str(&l, " first_off=");
        ln_u32(&l, (uint32_t)s_bin_first_bad_off);
        ln_str(&l, " extra=");
        ln_u32(&l, (uint32_t)s_bin_extra);
        ln_str(&l, " res=");
        ln_u32(&l, (uint32_t)res);
    }
    out_enqueue(msg);
}

/* 结算闸门：SEND OK 与 +IPD 回声两个条件都满足才结算（实板两者到达顺序不定：SEND OK 本地先到，
 * +IPD 回声需服务器往返后到；主机旧用例是回声先到，两种顺序都要兼容）。 */
static void try_finish_bin(void)
{
    if ((s_bin_active != 0u) && (s_bin_send_ok != 0u) && (s_bin_echo_done != 0u))
    {
        settle_bin(ESP_RES_OK);
    }
}

/* ---------------- esp_at I/O 与回调 ---------------- */

static int esp_io_write(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    /* S03：不再传入 200 ms 阻塞等待；忙时立即返回由上层按截止时间重试，避免 Input 卡顿 */
    return bsp_usart3_send(data, (uint32_t)len, 0u);
}

static size_t esp_io_on_rx_data(void *ctx, const uint8_t *data, size_t len)
{
    size_t i;
    char msg[M2_ESP_LINE_MAX];
    esp_ln_t l;

    (void)ctx;

    if (s_bin_active != 0u)
    {
        /* 逐字节精确比对；收满期望长度后再来的字节一律计为超额（不吞、不提前通过） */
        for (i = 0u; i < len; i++)
        {
            if (s_bin_matched < s_bin_expected_len)
            {
                if (data[i] != s_tx_payload[s_bin_matched])
                {
                    if (s_bin_mismatch_cnt == 0u)
                    {
                        s_bin_first_bad_off = s_bin_matched;
                    }
                    s_bin_mismatch_cnt++;
                }
                s_bin_matched++;
                if (s_bin_matched >= s_bin_expected_len)
                {
                    s_bin_echo_done = 1u;
                }
            }
            else
            {
                s_bin_extra++;
            }
        }
        if (s_bin_echo_done != 0u)
        {
            try_finish_bin();   /* 回声已收齐：若 SEND OK 也已确认则立即结算 */
        }
        return len;
    }

    /* 非 bin 模式：仅记录收到字节数，绝不打印载荷预览（防止敏感内容泄露，S05）。 */
    ln_init(&l, msg, sizeof(msg));
    ln_str(&l, "ESP RX len=");
    ln_u32(&l, (uint32_t)len);
    out_enqueue(msg);
    return len;
}

static void esp_io_on_cmd_done(void *ctx, esp_cmd_id_t cmd, esp_cmd_res_t res)
{
    char msg[M2_ESP_LINE_MAX];
    esp_ln_t l;

    (void)ctx;
    g_m2_esp_last_res = (uint32_t)res;

    if ((cmd == ESP_CMD_ATE0) && (res == ESP_RES_OK))
    {
        s_ate0_ok = 1u;   /* 仅确认 ATE0 后才允许 join 明文口令 */
    }

    if (s_init_seq_step != 0u)
    {
        if (res == ESP_RES_OK)
        {
            if (cmd == ESP_CMD_GMR)
            {
                ln_init(&l, msg, sizeof(msg));
                ln_str(&l, "ESP GMR ");
                ln_str(&l, s_esp.gmr_buf);
                out_enqueue(msg);
            }
            if (s_init_seq_step >= 7u)
            {
                s_init_seq_step = 0u;
                s_init_seq_next = 0u;
                out_enqueue("ESP INIT OK mode=STA mux=0 cipmode=0 cipdinfo=0");
            }
            else
            {
                s_init_seq_step++;
                s_init_seq_next = 1u;
            }
            return;
        }
        ln_init(&l, msg, sizeof(msg));
        ln_str(&l, "ESP INIT FAIL step=");
        ln_u32(&l, (uint32_t)s_init_seq_step);
        ln_str(&l, " cmd=");
        ln_str(&l, cmd_name(cmd));
        ln_str(&l, " res=");
        ln_str(&l, res_name(res));
        out_enqueue(msg);
        s_init_seq_step = 0u;
        s_init_seq_next = 0u;
        return;
    }

    if ((cmd == ESP_CMD_CIPSEND) && (s_bin_active != 0u))
    {
        if (res != ESP_RES_OK)
        {
            settle_bin(res);           /* 发送失败/超时才立即失败结算 */
        }
        else
        {
            s_bin_send_ok = 1u;        /* SEND OK 已确认；+IPD 回声可能稍后才到 */
            try_finish_bin();          /* 若回声此前已收齐（回声先于 SEND OK 的旧顺序）则此处结算 */
        }
    }

    ln_init(&l, msg, sizeof(msg));
    ln_str(&l, "ESP ");
    ln_str(&l, cmd_name(cmd));
    ln_str(&l, " ");
    ln_str(&l, res_name(res));
    if ((cmd == ESP_CMD_GMR) && (res == ESP_RES_OK))
    {
        ln_str(&l, " ");
        ln_str(&l, s_esp.gmr_buf);
    }
    else if ((cmd == ESP_CMD_CIFSR) && (res == ESP_RES_OK))
    {
        ln_str(&l, " ip=");
        ln_str(&l, (s_esp.sta_ip[0] != '\0') ? s_esp.sta_ip : "none");
    }
    out_enqueue(msg);
}

static void esp_io_on_urc(void *ctx, esp_urc_t urc)
{
    (void)ctx;
    switch (urc)
    {
        case ESP_URC_READY:           out_enqueue("ESP URC ready"); break;
        case ESP_URC_WIFI_CONNECTED:  out_enqueue("ESP URC WIFI_CONNECTED"); break;
        case ESP_URC_WIFI_GOT_IP:     out_enqueue("ESP URC WIFI_GOT_IP"); break;
        case ESP_URC_WIFI_DISCONNECT: out_enqueue("ESP URC WIFI_DISCONNECT"); break;
        case ESP_URC_TCP_CONNECT:     out_enqueue("ESP URC TCP_CONNECT"); break;
        case ESP_URC_TCP_CLOSED:      out_enqueue("ESP URC TCP_CLOSED"); break;
        case ESP_URC_BUSY:            out_enqueue("ESP URC BUSY"); break;
        default: break;
    }
}

/* ---------------- init 序列推进与测试载荷生成 ---------------- */

static void step_init_sequence(uint32_t now_ms)
{
    esp_err_t err = ESP_OK;

    if ((s_init_seq_step == 0u) || (s_init_seq_next == 0u) || (esp_at_is_busy(&s_esp) != 0))
    {
        return;
    }
    s_init_seq_next = 0u;

    switch (s_init_seq_step)
    {
        case 1u: err = esp_at_cmd_at(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS); break;
        case 2u: err = esp_at_cmd_ate0(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS); break;
        case 3u: err = esp_at_cmd_gmr(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS); break;
        case 4u: err = esp_at_cmd_cwmode_sta(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS); break;
        case 5u: err = esp_at_cmd_cipmux_single(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS); break;
        case 6u: err = esp_at_cmd_cipmode(&s_esp, 0, now_ms, M2_ESP_TMO_SHORT_MS); break;
        case 7u: err = esp_at_cmd_cipdinfo_off(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS); break;
        default: s_init_seq_step = 0u; return;
    }

    if (err != ESP_OK)
    {
        s_init_seq_step = 0u;
        out_enqueue("ESP INIT FAIL start_err");
    }
}

/* 构造含控制字符与伪 AT 文本的二进制测试包，验证全字节兼容性。 */
static void fill_binary_pattern(uint8_t *buf, uint16_t len)
{
    static const uint8_t probe[] = {
        0x1Eu, 0x00u, 0x0Au, '\r', '\n', '+', '+', '+',
        'C', 'L', 'O', 'S', 'E', 'D', '\r', '\n',
        '+', 'I', 'P', 'D', ',', '9', ':', 'O', 'K', '\r', '\n', 0xFFu
    };
    uint16_t i;
    uint16_t plen = (uint16_t)sizeof(probe);

    for (i = 0u; i < len; i++)
    {
        if (i < plen)
        {
            buf[i] = probe[i];
        }
        else
        {
            buf[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
        }
    }
}

/* ---------------- 控制台命令解析 ---------------- */

static int parse_u32(const char *s, uint32_t *out)
{
    uint32_t v = 0u;
    size_t i = 0u;

    if ((s == NULL) || (s[0] == '\0'))
    {
        return 0;
    }
    while (s[i] != '\0')
    {
        uint32_t digit;
        if ((s[i] < '0') || (s[i] > '9'))
        {
            return 0;
        }
        digit = (uint32_t)(s[i] - '0');
        /* 每位先精确查溢出：v*10+digit 不得超过 UINT32_MAX，杜绝 4294967297 绕回 1(W07) */
        if (v > ((0xFFFFFFFFu - digit) / 10u))
        {
            return 0;
        }
        v = (v * 10u) + digit;
        i++;
    }
    *out = v;
    return 1;
}

static char *skip_ws(char *p)
{
    while ((*p == ' ') || (*p == '\t'))
    {
        p++;
    }
    return p;
}

static char *next_token(char **pp)
{
    char *p = skip_ws(*pp);
    char *tok;

    if (*p == '\0')
    {
        *pp = p;
        return NULL;
    }
    tok = p;
    while ((*p != '\0') && (*p != ' ') && (*p != '\t'))
    {
        p++;
    }
    if (*p != '\0')
    {
        *p++ = '\0';
    }
    *pp = p;
    return tok;
}

static void report_stat(void)
{
    char msg[M2_ESP_LINE_MAX];
    esp_ln_t l;

    /* 第一行：链路/收发/线路错计数 */
    ln_init(&l, msg, sizeof(msg));
    ln_str(&l, "ESP STAT baud="); ln_u32(&l, bsp_usart3_get_baud());
    ln_str(&l, " wifi=");        ln_u32(&l, (uint32_t)s_esp.wifi_got_ip);
    ln_str(&l, " tcp=");         ln_u32(&l, (uint32_t)s_esp.tcp_connected);
    ln_str(&l, " rx=");          ln_u32(&l, g_esp_rx_bytes);
    ln_str(&l, " tx=");          ln_u32(&l, g_esp_tx_bytes);
    ln_str(&l, " ovf=");         ln_u32(&l, g_esp_rx_overflow);
    ln_str(&l, " ore=");         ln_u32(&l, g_esp_rx_ore);
    ln_str(&l, " fe=");          ln_u32(&l, g_esp_rx_fe);
    ln_str(&l, " ne=");          ln_u32(&l, g_esp_rx_ne);
    ln_str(&l, " pe=");          ln_u32(&l, g_esp_rx_pe);
    ln_str(&l, " rec=");         ln_u32(&l, g_esp_rx_recovery);
    out_enqueue(msg);

    /* 第二行：解析/IPD/命令终态/TX 错/诊断丢行/bin 终态（同一快照） */
    ln_init(&l, msg, sizeof(msg));
    ln_str(&l, "ESP STAT2 ipd=");   ln_u32(&l, s_esp.stats.rx_ipd_frames);
    ln_str(&l, " ipdb=");           ln_u32(&l, s_esp.stats.rx_ipd_bytes);
    ln_str(&l, " drop=");           ln_u32(&l, s_esp.stats.rx_ipd_dropped);
    ln_str(&l, " perr=");           ln_u32(&l, s_esp.stats.parse_errors);
    ln_str(&l, " ok=");             ln_u32(&l, s_esp.stats.cmd_ok);
    ln_str(&l, " fail=");           ln_u32(&l, s_esp.stats.cmd_fail);
    ln_str(&l, " tmo=");            ln_u32(&l, s_esp.stats.cmd_timeouts);
    ln_str(&l, " txerr=");          ln_u32(&l, g_esp_tx_errors);
    ln_str(&l, " ddrop=");          ln_u32(&l, g_m2_esp_out_dropped);
    ln_str(&l, " binp=");           ln_u32(&l, g_m2_esp_bin_pass);
    ln_str(&l, " binf=");           ln_u32(&l, g_m2_esp_bin_fail);
    out_enqueue(msg);
}

static void handle_console_cmd(char *line, uint32_t now_ms)
{
    char *p = line;
    char *cmd = next_token(&p);
    esp_err_t err = ESP_OK;

    if (cmd == NULL)
    {
        return;
    }
    g_m2_esp_cmds++;

    if (strcmp(cmd, "help") == 0)
    {
        out_enqueue("ESP CMDS: help|baud <r>|at|gmr|init|join <ssid> <pwd>|leave|ip");
        out_enqueue("ESP CMDS: tcp <host> <port>|close|send <txt>|bin [n]|raw <at>|abort|stat");
        return;
    }
    if (strcmp(cmd, "stat") == 0)
    {
        report_stat();
        return;
    }
    if (strcmp(cmd, "abort") == 0)
    {
        s_init_seq_step = 0u;
        s_init_seq_next = 0u;
        s_bin_active = 0u;
        esp_at_abort_cmd(&s_esp);
        out_enqueue("ESP ABORTED");
        return;
    }
    if (strcmp(cmd, "baud") == 0)
    {
        char *arg = next_token(&p);
        uint32_t rate = 0u;
        if ((arg == NULL) || (parse_u32(arg, &rate) == 0) || (bsp_usart3_set_baud(rate) != 0))
        {
            out_enqueue("ESP BAUD ERR");
        }
        else
        {
            char msg[64];
            esp_ln_t l;
            esp_at_reset_parser(&s_esp);
            ln_init(&l, msg, sizeof(msg));
            ln_str(&l, "ESP BAUD OK rate=");
            ln_u32(&l, rate);
            out_enqueue(msg);
        }
        return;
    }
    if (strcmp(cmd, "at") == 0)
    {
        err = esp_at_cmd_at(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS);
    }
    else if (strcmp(cmd, "gmr") == 0)
    {
        err = esp_at_cmd_gmr(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS);
    }
    else if (strcmp(cmd, "init") == 0)
    {
        if ((s_init_seq_step != 0u) || (esp_at_is_busy(&s_esp) != 0))
        {
            err = ESP_ERR_BUSY;
        }
        else
        {
            s_init_seq_step = 1u;
            s_init_seq_next = 1u;
            step_init_sequence(now_ms);
            return;
        }
    }
    else if (strcmp(cmd, "join") == 0)
    {
        char *ssid = next_token(&p);
        char *pwd = next_token(&p);
        if (ssid == NULL)
        {
            out_enqueue("ESP JOIN ERR usage: join <ssid> [pwd]");
            return;
        }
        if (pwd == NULL)
        {
            pwd = "";
        }
        if (s_ate0_ok == 0u)
        {
            out_enqueue("ESP JOIN DENY run 'init' (ATE0) first");
            return;
        }
        err = esp_at_cmd_cwjap(&s_esp, ssid, pwd, now_ms, M2_ESP_TMO_JOIN_MS);
        if (err == ESP_OK)
        {
            /* 严格禁止打印 pwd，只回显非敏感操作状态。 */
            out_enqueue("ESP JOIN SENT (waiting OK/FAIL)");
            return;
        }
    }
    else if (strcmp(cmd, "leave") == 0)
    {
        err = esp_at_cmd_cwqap(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS);
    }
    else if (strcmp(cmd, "ip") == 0)
    {
        err = esp_at_cmd_cifsr(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS);
    }
    else if (strcmp(cmd, "tcp") == 0)
    {
        char *host = next_token(&p);
        char *port_s = next_token(&p);
        uint32_t port = 0u;
        if ((host == NULL) || (port_s == NULL) || (parse_u32(port_s, &port) == 0) ||
            (port == 0u) || (port > 65535u))
        {
            out_enqueue("ESP TCP ERR usage: tcp <host> <port>");
            return;
        }
        err = esp_at_cmd_cipstart_tcp(&s_esp, host, (uint16_t)port, now_ms, M2_ESP_TMO_TCP_MS);
    }
    else if (strcmp(cmd, "close") == 0)
    {
        err = esp_at_cmd_cipclose(&s_esp, now_ms, M2_ESP_TMO_SHORT_MS);
    }
    else if (strcmp(cmd, "send") == 0)
    {
        char *txt = skip_ws(p);
        size_t len = strlen(txt);
        if (esp_send_idle() == 0)
        {
            out_enqueue("ESP BUSY");
            return;
        }
        if ((len == 0u) || (len > sizeof(s_tx_payload)))
        {
            out_enqueue("ESP SEND ERR usage: send <text>");
            return;
        }
        (void)memcpy(s_tx_payload, txt, len);
        s_bin_active = 0u;
        err = esp_at_cmd_cipsend(&s_esp, s_tx_payload, len, now_ms, M2_ESP_TMO_SEND_MS);
    }
    else if (strcmp(cmd, "bin") == 0)
    {
        char *arg = next_token(&p);
        uint32_t n = M2_ESP_BIN_DEFAULT;
        if (esp_send_idle() == 0)
        {
            out_enqueue("ESP BUSY");
            return;
        }
        if ((arg != NULL) && ((parse_u32(arg, &n) == 0) || (n == 0u) || (n > M2_ESP_BIN_MAX)))
        {
            out_enqueue("ESP BIN ERR range 1..1024");
            return;
        }
        fill_binary_pattern(s_tx_payload, (uint16_t)n);
        s_bin_active = 1u;
        s_bin_expected_len = (uint16_t)n;
        s_bin_matched = 0u;
        s_bin_mismatch_cnt = 0u;
        s_bin_first_bad_off = 0u;
        s_bin_extra = 0u;
        s_bin_echo_done = 0u;
        s_bin_send_ok = 0u;
        s_bin_ovf0 = g_esp_rx_overflow;
        s_bin_ore0 = g_esp_rx_ore;
        s_bin_start_ms = now_ms;
        s_bin_deadline_ms = now_ms + M2_ESP_BIN_TIMEOUT_MS;
        err = esp_at_cmd_cipsend(&s_esp, s_tx_payload, (size_t)n, now_ms, M2_ESP_TMO_SEND_MS);
        if (err != ESP_OK)
        {
            s_bin_active = 0u;
        }
    }
    else if (strcmp(cmd, "raw") == 0)
    {
        char *raw = skip_ws(p);
        /* 只读白名单：仅允许只读查询命令，其余（含 CWJAP/含空格歧义）一律拒绝(S05) */
        static const char *const allow[] = {
            "AT+GMR", "AT+CIFSR", "AT+CIPSTATUS", "AT+CWSTATE",
            "AT+CIPMUX?", "AT+CIPMODE?", "AT+CIPDINFO?", "AT+CIPSTATUS?"
        };
        size_t ai;
        int ok = 0;
        if (raw[0] == '\0')
        {
            out_enqueue("ESP RAW ERR empty");
            return;
        }
        for (ai = 0u; ai < (sizeof(allow) / sizeof(allow[0])); ai++)
        {
            if (strncmp(raw, allow[ai], strlen(allow[ai])) == 0)
            {
                ok = 1;
                break;
            }
        }
        if (ok == 0)
        {
            out_enqueue("ESP RAW DENY readonly whitelist only");
            return;
        }
        err = esp_at_cmd_raw(&s_esp, raw, now_ms, M2_ESP_TMO_SHORT_MS);
    }
    else
    {
        out_enqueue("ESP UNKNOWN CMD (send 'help')");
        return;
    }

    if (err == ESP_ERR_BUSY)
    {
        out_enqueue("ESP BUSY");
    }
    else if (err != ESP_OK)
    {
        out_enqueue("ESP CMD START ERR");
    }
}

static void poll_console_rx(uint32_t now_ms)
{
    uint8_t buf[64];
    uint32_t n = bsp_uart1_read_rx(buf, (uint32_t)sizeof(buf));
    uint32_t i;

    for (i = 0u; i < n; i++)
    {
        uint8_t b = buf[i];
        if (b == (uint8_t)'\r')
        {
            continue;
        }
        if (b == (uint8_t)'\n')
        {
            if (s_cmd_overflow != 0u)
            {
                out_enqueue("ESP CMD TOO LONG");
            }
            else if (s_cmd_len > 0u)
            {
                s_cmd_buf[s_cmd_len] = '\0';
                handle_console_cmd(s_cmd_buf, now_ms);
            }
            /* 执行后立即清零命令缓冲，避免 join 密码残留在 RAM。 */
            clear_cmd_buf();
            continue;
        }
        if (s_cmd_len < (M2_ESP_CMD_MAX - 1u))
        {
            s_cmd_buf[s_cmd_len++] = (char)b;
        }
        else
        {
            s_cmd_overflow = 1u;
        }
    }
}

/* ---------------- 主循环入口（每 10 ms 调用一次） ---------------- */

void m2_esp_loop(uint32_t loopn, uint32_t now_ms)
{
    uint32_t rounds = 0u;

    s_last_now_ms = now_ms;

    if (loopn == M2_ESP_INIT_LOOP)
    {
        esp_at_io_t io;
        io.write = esp_io_write;
        io.on_rx_data = esp_io_on_rx_data;
        io.on_cmd_done = esp_io_on_cmd_done;
        io.on_urc = esp_io_on_urc;
        io.on_line = NULL;

        /* 完整复位内部状态（生产仅在 loopn==20 触发一次；测试可反复调用得到干净起点） */
        s_bin_active = 0u;
        s_bin_echo_done = 0u;
        s_bin_send_ok = 0u;
        s_bin_matched = 0u;
        s_bin_expected_len = 0u;
        s_bin_mismatch_cnt = 0u;
        s_bin_extra = 0u;
        s_init_seq_step = 0u;
        s_init_seq_next = 0u;
        s_cmd_len = 0u;
        s_cmd_overflow = 0u;
        s_ate0_ok = 0u;
        s_out_head = 0u;
        s_out_tail = 0u;

        bsp_usart3_init(BSP_USART3_DEFAULT_BAUD);
        (void)esp_at_init(&s_esp, &io, NULL);
        g_m2_esp_init_done = 1u;
        out_enqueue("ESP READY baud=115200 U13_MUST_BE_EMPTY (send 'help')");
        return;
    }

    if (g_m2_esp_init_done == 0u)
    {
        return;
    }

    /* 1) 任务上下文恢复可能因线路错停收的 USART3 RX DMA */
    bsp_usart3_service();

    /* 2) 分批抽干 USART3 4 KiB 循环环并喂入 esp_at（每周期上限 4×256 = 1024 B） */
    while (rounds < 4u)
    {
        uint32_t got = bsp_usart3_read(s_rx_tmp, (uint32_t)sizeof(s_rx_tmp));
        if (got == 0u)
        {
            break;
        }
        esp_at_feed(&s_esp, s_rx_tmp, (size_t)got, now_ms);
        rounds++;
    }

    /* 3) 推进 AT 超时与自动 init 序列 */
    esp_at_tick(&s_esp, now_ms);
    step_init_sequence(now_ms);

    /* 4) 二进制回声超时检查（统一经 settle_bin 结算，避免重复计数） */
    if ((s_bin_active != 0u) && (lock_deadline_expired(now_ms, s_bin_deadline_ms) != 0))
    {
        settle_bin(ESP_RES_TIMEOUT);
    }

    /* 5) 读 USART1 控制台命令 */
    poll_console_rx(now_ms);

    /* 6) 避开整秒心跳（loopn % 100 == 0）向 USART1 刷出一条诊断行 */
    if ((loopn % 100u) != 0u)
    {
        out_flush_one();
    }
}

#endif /* M2_ESP */
