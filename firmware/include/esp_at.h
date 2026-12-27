/*
 * ESP-01 / ESP8266 纯 C AT 驱动核与二进制分流解析器（零 HAL / 零 RTOS / 零动态分配）。
 *
 * 依据 docs/04 §1、docs/11 §3、docs/17 P2(N1)：
 *   - 支持显式长度模式（AT+CIPMODE=0 + AT+CIPSEND=<len> / +IPD,<len>:<binary>）作为主路径：
 *     在识别 "+IPD,<len>:" 后立即切入精确字节计数的二进制态，期间绝不扫描 \r\n、OK、ERROR、
 *     CLOSED 或 +++，100% 兼容任意 0x00..0xFF 载荷（包括后续 TLS 1.3 密文流）。
 *   - 同时提供透传对比模式开关（仅 M2_ESP 实板对照验证），透传态下所有字节直通二进制回调。
 *   - 异步 URC（WIFI CONNECTED / WIFI GOT IP / WIFI DISCONNECT / CONNECT / CLOSED / ready / busy）
 *     可在任意时刻识别并更新链路状态，不干扰在途 AT 命令或二进制载荷。
 *   - 32 位毫秒时间戳回绕安全（复用 lock_deadline_expired）。
 *   - 安全约束：WiFi 密码只写入临时栈发送缓冲并在发完后立即清零，不留存结构体、不入日志。
 */
#ifndef ESP_AT_H
#define ESP_AT_H

#include <stddef.h>
#include <stdint.h>

#define ESP_AT_LINE_MAX           192u   /* 单行 AT 文本缓冲上限（不含终止符） */
#define ESP_AT_IPD_HEAD_MAX       48u    /* "+IPD,<len>[,meta]:" 头缓冲上限 */
#define ESP_AT_IPD_MAX_LEN        2048u  /* 单条 +IPD 允许的最大二进制载荷字节数 */
#define ESP_AT_GMR_MAX            192u   /* AT+GMR 版本信息捕获缓冲上限 */
#define ESP_AT_IP_MAX             20u    /* STA IP 字符串缓冲上限 */
#define ESP_AT_CMD_BUF_MAX        256u   /* 单条构造 AT 命令缓冲上限 */
#define ESP_AT_TX_MAX_LEN         2048u  /* 单次 AT+CIPSEND 最大发送字节数 */
#define ESP_AT_IPD_TIMEOUT_MS     200u   /* +IPD 头/载荷单段持续无进展的接收期限 */

typedef enum
{
    ESP_OK = 0,
    ESP_ERR_PARAM = -1,
    ESP_ERR_BUSY = -2,
    ESP_ERR_IO = -3,
    ESP_ERR_STATE = -4,
    ESP_ERR_OVERFLOW = -5
} esp_err_t;

typedef enum
{
    ESP_CMD_NONE = 0,
    ESP_CMD_AT,
    ESP_CMD_ATE0,
    ESP_CMD_GMR,
    ESP_CMD_CWMODE,
    ESP_CMD_CIPMUX,
    ESP_CMD_CIPMODE,
    ESP_CMD_CIPDINFO,
    ESP_CMD_CWJAP,
    ESP_CMD_CWQAP,
    ESP_CMD_CIFSR,
    ESP_CMD_CIPSTART,
    ESP_CMD_CIPCLOSE,
    ESP_CMD_CIPSTATUS,
    ESP_CMD_CIPSEND,
    ESP_CMD_RAW
} esp_cmd_id_t;

typedef enum
{
    ESP_RES_OK = 0,
    ESP_RES_ERROR = 1,
    ESP_RES_FAIL = 2,
    ESP_RES_SEND_FAIL = 3,
    ESP_RES_TIMEOUT = 4,
    ESP_RES_ABORTED = 5
} esp_cmd_res_t;

typedef enum
{
    ESP_URC_NONE = 0,
    ESP_URC_READY,
    ESP_URC_WIFI_CONNECTED,
    ESP_URC_WIFI_GOT_IP,
    ESP_URC_WIFI_DISCONNECT,
    ESP_URC_TCP_CONNECT,
    ESP_URC_TCP_CLOSED,
    ESP_URC_BUSY
} esp_urc_t;

typedef enum
{
    ESP_PARSE_TEXT = 0,
    ESP_PARSE_IPD_HEAD = 1,
    ESP_PARSE_IPD_DATA = 2,
    ESP_PARSE_PASSTHROUGH = 3,
    ESP_PARSE_DESYNC = 4        /* 失同步隔离：非法头/超时后丢弃字节，直至 reset_parser */
} esp_parse_state_t;

typedef enum
{
    ESP_TX_IDLE = 0,
    ESP_TX_WAIT_OK = 1,
    ESP_TX_WAIT_PROMPT = 2,
    ESP_TX_WAIT_SEND_DONE = 3
} esp_tx_state_t;

/* 底层 I/O 与上层事件回调接口（均在任务/调用者上下文执行，不在 ISR 中调用）。 */
typedef struct
{
    /* 向 USART3 发送 len 字节原始数据；返回 0 表示已受理/发完，非 0 表示失败。 */
    int (*write)(void *ctx, const uint8_t *data, size_t len);
    /* 收到来自 +IPD（或透传模式）的纯二进制片段；返回实际消费字节数（< len 时差额计 dropped）。 */
    size_t (*on_rx_data)(void *ctx, const uint8_t *data, size_t len);
    /* 当前在途 AT 命令结束通知（可为 NULL）。 */
    void (*on_cmd_done)(void *ctx, esp_cmd_id_t cmd, esp_cmd_res_t res);
    /* 异步 URC 通知（可为 NULL）。 */
    void (*on_urc)(void *ctx, esp_urc_t urc);
    /* 普通文本行透传观测（仅诊断用，可为 NULL；不接收二进制数据）。 */
    void (*on_line)(void *ctx, const char *line);
} esp_at_io_t;

typedef struct
{
    uint32_t rx_bytes;            /* 喂入解析器的总字节数 */
    uint32_t rx_lines;            /* 解析出的 AT 文本行数 */
    uint32_t rx_ipd_frames;       /* 解析出的合法 +IPD 帧数 */
    uint32_t rx_ipd_bytes;        /* 经 +IPD（或透传）进入二进制回调的总字节数 */
    uint32_t rx_ipd_dropped;      /* 因上层回调消费不足丢弃的二进制字节数 */
    uint32_t line_truncated;      /* 超出 ESP_AT_LINE_MAX 被截断的文本行数 */
    uint32_t parse_errors;        /* 畸形 +IPD 头/非法长度/超限次数 */
    uint32_t cmd_started;         /* 发起的命令总数 */
    uint32_t cmd_ok;              /* 成功完成的命令数 */
    uint32_t cmd_fail;            /* 失败结束的命令数（ERROR/FAIL/SEND FAIL） */
    uint32_t cmd_timeouts;        /* 超时结束的命令数 */
    uint32_t tx_data_frames;      /* 成功完成的 CIPSEND 数据帧数 */
    uint32_t tx_data_bytes;       /* 成功完成的 CIPSEND 数据字节数 */
    uint32_t urc_ready;           /* 模块上电/重启 ready 次数 */
    uint32_t urc_wifi_disc;       /* WIFI DISCONNECT 次数 */
    uint32_t urc_tcp_closed;      /* TCP CLOSED 次数 */
    uint32_t urc_busy;            /* busy p.../s... 次数 */
} esp_at_stats_t;

typedef struct
{
    esp_at_io_t       io;
    void             *io_ctx;

    /* 流解析器状态 */
    esp_parse_state_t parse_state;
    char              line_buf[ESP_AT_LINE_MAX + 1u];
    uint16_t          line_len;
    uint8_t           line_overflow;
    char              ipd_head[ESP_AT_IPD_HEAD_MAX + 1u];
    uint8_t           ipd_head_len;
    uint32_t          ipd_remaining;
    uint8_t           ipd_match_pos; /* 正在匹配 "+IPD," 的前缀游标 0..5 */
    uint32_t          ipd_deadline_ms; /* +IPD 头/载荷单段接收期限（无进展即失步） */

    /* 命令事务状态 */
    esp_tx_state_t    tx_state;
    esp_cmd_id_t      active_cmd;
    uint32_t          cmd_deadline_ms;
    const uint8_t    *pending_payload;
    size_t            pending_payload_len;
    uint8_t           already_connected; /* 捕获到 ALREADY CONNECTED 标志 */
    uint8_t           cip_status;        /* 最近一次 CIPSTATUS 回报的 STATUS:<n>（0xFF=未捕获） */
    uint8_t           cip_status_valid;

    /* 链路状态与捕获的非敏感只读信息 */
    uint8_t           wifi_connected;
    uint8_t           wifi_got_ip;
    uint8_t           tcp_connected;
    char              gmr_buf[ESP_AT_GMR_MAX + 1u];
    uint16_t          gmr_len;
    char              sta_ip[ESP_AT_IP_MAX + 1u];

    esp_at_stats_t    stats;
} esp_at_t;

/* 初始化驱动核；io 必须至少提供 write 回调。成功返回 ESP_OK。 */
esp_err_t esp_at_init(esp_at_t *esp, const esp_at_io_t *io, void *io_ctx);

/* 仅复位解析器与在途命令（例如串口硬件错误恢复/换波特率后调用），保留累计统计。 */
void esp_at_reset_parser(esp_at_t *esp);

/* 向流解析器喂入从串口收到的原始字节块（支持 1 字节逐喂、拆包、粘包）。 */
void esp_at_feed(esp_at_t *esp, const uint8_t *data, size_t len, uint32_t now_ms);

/* 周期推进超时检测（32 位 now_ms 回绕安全）。 */
void esp_at_tick(esp_at_t *esp, uint32_t now_ms);

/* 切换透传解析模式（1=纯二进制直通，0=恢复 AT/+IPD 文本分流）。仅用于 M2_ESP 对照试验。 */
esp_err_t esp_at_set_passthrough(esp_at_t *esp, int enable);

/* 取消在途命令（若在途则回调 ESP_RES_ABORTED）。 */
void esp_at_abort_cmd(esp_at_t *esp);

/* 查询是否有在途 AT 命令（1=忙，0=空闲）。 */
int esp_at_is_busy(const esp_at_t *esp);

/* ---- 命令发起接口（非阻塞，发完请求即返回，结果经 on_cmd_done 通知） ---- */

esp_err_t esp_at_cmd_at(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_ate0(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_gmr(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_cwmode_sta(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_cipmux_single(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_cipmode(esp_at_t *esp, int passthrough, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_cipdinfo_off(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_cifsr(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_cwqap(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_cipclose(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
esp_err_t esp_at_cmd_cipstatus(esp_at_t *esp, uint32_t now_ms, uint32_t timeout_ms);
/* 返回最近一次 CIPSTATUS 捕获的 STATUS 编号；未捕获或非法返回 -1。 */
int esp_at_get_cip_status(const esp_at_t *esp);

/* 加入 Wi-Fi AP；内部自动按乐鑫规则转义 \ " , 并在发送后立即清零栈缓冲。 */
esp_err_t esp_at_cmd_cwjap(esp_at_t *esp, const char *ssid, const char *pwd,
                           uint32_t now_ms, uint32_t timeout_ms);

/* 建立单连接 TCP（AT+CIPSTART="TCP","<host>",<port>）。host 不允许控制符或引号。 */
esp_err_t esp_at_cmd_cipstart_tcp(esp_at_t *esp, const char *host, uint16_t port,
                                  uint32_t now_ms, uint32_t timeout_ms);

/*
 * 显式长度发送二进制数据（两阶段：AT+CIPSEND=<len>\r\n → 等 '>' → 发 data → 等 SEND OK）。
 * 调用者须保证 data 指向的缓冲在收到 on_cmd_done(ESP_CMD_CIPSEND, ...) 或 abort 前持续有效。
 */
esp_err_t esp_at_cmd_cipsend(esp_at_t *esp, const uint8_t *data, size_t len,
                             uint32_t now_ms, uint32_t timeout_ms);

/* 发送自定义原始 AT 命令（自动附加 \r\n，不用于含秘密口令的命令）。 */
esp_err_t esp_at_cmd_raw(esp_at_t *esp, const char *cmd, uint32_t now_ms, uint32_t timeout_ms);

/* ---- 纯辅助构建/转义函数（公开以便主机单测直接覆盖边界） ---- */

/* 按乐鑫 AT 字符串规则转义 \ " , ；拒绝含 <0x20 或 0x7F 控制字符的输入。 */
esp_err_t esp_at_escape_str(const char *src, char *dst, size_t dst_cap, size_t *out_len);

/* 构造 AT+CWJAP="<esc_ssid>","<esc_pwd>"\r\n，返回写入字节数（不含终止符），失败返回 0。 */
size_t esp_at_build_cwjap(char *dst, size_t dst_cap, const char *ssid, const char *pwd);

/* 构造 AT+CIPSTART="TCP","<host>",<port>\r\n，失败返回 0。 */
size_t esp_at_build_cipstart_tcp(char *dst, size_t dst_cap, const char *host, uint16_t port);

/* 构造 AT+CIPSEND=<len>\r\n，失败返回 0。 */
size_t esp_at_build_cipsend(char *dst, size_t dst_cap, size_t len);

#endif /* ESP_AT_H */
