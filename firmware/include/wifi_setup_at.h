/*
 * wifi_setup_at.h —— 手机配网专用 AP 模式 AT 事务引擎（纯 C / 零 HAL / 零 RTOS / 零动态分配）。
 *
 * 定位（docs/26 §4、docs/04 附录 wifi-setup-draft）：
 *   - 与 esp_at.c 的 STA 单连接解析器分离：本引擎只服务于"纯 AP 收表单 → 关服务 → 纯 STA 试连"
 *     的临时配网窗口，独占 USART3（01 在进入配网前先 net_esp_sta_stop()）。
 *   - 多连接格式：本引擎单独实现 +IPD,<id>,<len>: 的分流（STA 单连接 +IPD,<len>: 保持不动）。
 *     二进制负载正文中的 "OK"/"+IPD," 绝不能被当成 AT 文本事件。
 *   - 提供非阻塞 AT 命令事务（发命令 → 等 OK/ERROR/FAIL/'>' prompt/SEND OK），
 *     逐条回查结果经 on_line 上报给上层解析（CWSAP_CUR? / CIPAP_CUR? / CIFSR 等）。
 *   - 只搬运 AT 文本，不建立 TCP 业务连接（业务连接由网络组 net_esp_sta 负责，本模块不重写）。
 *
 * 安全：
 *   - 含 SSID/口令的命令（CWSAP/CWJAP）由本模块内部按乐鑫规则转义并在发送后清零栈缓冲。
 *   - 不含口令；不打印命令正文。上层负责日志脱敏。
 */
#ifndef WIFI_SETUP_AT_H
#define WIFI_SETUP_AT_H

#include <stddef.h>
#include <stdint.h>

#define WSA_LINE_MAX           192u   /* 单行 AT 文本缓冲（不含终止符） */
#define WSA_IPD_HEAD_MAX       32u    /* "+IPD,<id>,<len>:" 头缓冲上限（含 id/len 数字） */
#define WSA_IPD_MAX_LEN        2048u  /* 单条 +IPD 允许的最大二进制载荷字节数 */
#define WSA_CMD_BUF_MAX        320u   /* 单条构造 AT 命令缓冲上限 */
#define WSA_IPD_TIMEOUT_MS     200u   /* +IPD 头/载荷单段无进展的接收期限 */

typedef enum
{
    WSA_OK = 0,
    WSA_ERR_PARAM = -1,
    WSA_ERR_BUSY = -2,
    WSA_ERR_IO = -3,
    WSA_ERR_STATE = -4,
    WSA_ERR_OVERFLOW = -5
} wsa_err_t;

typedef enum
{
    WSA_PARSE_TEXT = 0,
    WSA_PARSE_IPD_HEAD = 1,
    WSA_PARSE_IPD_DATA = 2,
    WSA_PARSE_DESYNC = 3     /* 非法头/超时后隔离，直至 wifi_setup_at_reset_parser */
} wsa_parse_state_t;

typedef enum
{
    WSA_TX_IDLE = 0,
    WSA_TX_WAIT_OK = 1,
    WSA_TX_WAIT_PROMPT = 2,
    WSA_TX_WAIT_SEND_DONE = 3
} wsa_tx_state_t;

/*
 * 回调接口（均在调用者任务上下文执行，禁止在 ISR 内调用）。
 *   write      : 向 USART3 发送原始字节；返回 0 表示已受理。
 *   on_line    : 一条 AT 文本行（不含 \r\n）；供上层捕获 +CIFSR/CWSAP_CUR?/CIPAP_CUR? 与
 *                <id>,CONNECT/<id>,CLOSED 等事件。终态行（OK/ERROR/FAIL/SEND OK）也会回调。
 *   on_cmd_done: 当前在途事务结束；ok=1 表示收到 OK/SEND OK，0 表示 ERROR/FAIL/超时/中止。
 *   on_ipd     : 多连接 +IPD 二进制负载（id=连接号，data/len 为负载）。返回消费字节数（<len 计 dropped）。
 */
typedef struct
{
    int    (*write)(void *ctx, const uint8_t *data, size_t len);
    void   (*on_line)(void *ctx, const char *line);
    void   (*on_cmd_done)(void *ctx, int ok);
    size_t (*on_ipd)(void *ctx, uint8_t link_id, const uint8_t *data, size_t len);
} wsa_io_t;

typedef struct
{
    uint32_t rx_lines;       /* 解析出的文本行数 */
    uint32_t rx_ipd_frames;  /* 合法 +IPD 帧数 */
    uint32_t rx_ipd_bytes;   /* 进入 on_ipd 的二进制字节数 */
    uint32_t rx_ipd_dropped; /* 上层未消费而丢弃的二进制字节数 */
    uint32_t parse_errors;   /* 畸形 +IPD 头/非法长度/超限/失步次数 */
    uint32_t line_truncated; /* 超长文本行被截断次数 */
    uint32_t cmd_ok;         /* 成功完成的事务数 */
    uint32_t cmd_fail;       /* 失败/超时/中止的事务数 */
} wsa_stats_t;

typedef struct
{
    wsa_io_t io;
    void    *io_ctx;

    /* 流解析器 */
    wsa_parse_state_t parse_state;
    char     line_buf[WSA_LINE_MAX + 1u];
    uint16_t line_len;
    uint8_t  line_overflow;
    char     ipd_head[WSA_IPD_HEAD_MAX + 1u];
    uint8_t  ipd_head_len;
    uint32_t ipd_remaining;
    uint8_t  ipd_link_id;
    uint8_t  ipd_match_pos;      /* 匹配 "+IPD," 前缀游标 0..5 */
    uint32_t ipd_deadline_ms;

    /* 事务 */
    wsa_tx_state_t tx_state;
    uint32_t cmd_deadline_ms;
    const uint8_t *pending_payload;
    size_t         pending_payload_len;
    uint8_t        pending_link;

    wsa_stats_t stats;
} wifi_setup_at_t;

/* 初始化；io.write 必须非空。成功返回 WSA_OK。 */
int wifi_setup_at_init(wifi_setup_at_t *at, const wsa_io_t *io, void *io_ctx);

/* 复位解析器与在途事务（保留统计）。 */
void wifi_setup_at_reset_parser(wifi_setup_at_t *at);

/* 喂入 USART3 原始字节（AT 文本 + +IPD 多连接二进制），支持逐字节/拆包/粘包。 */
void wifi_setup_at_feed(wifi_setup_at_t *at, const uint8_t *data, size_t len, uint32_t now_ms);

/* 周期推进超时（32 位回绕安全）。 */
void wifi_setup_at_tick(wifi_setup_at_t *at, uint32_t now_ms);

/* 1=有在途事务；0=空闲。 */
int wifi_setup_at_is_busy(const wifi_setup_at_t *at);

/* 中止在途事务（若在途则回调 on_cmd_done(ok=0)）。 */
void wifi_setup_at_abort(wifi_setup_at_t *at);

/* 发送自定义 AT 文本命令（自动附加 \r\n）；不能用于含口令的命令。忙返回 WSA_ERR_BUSY。 */
int wifi_setup_at_exec(wifi_setup_at_t *at, const char *cmd, uint32_t now_ms, uint32_t timeout_ms);

/*
 * 构造并发送 AT+CWJAP_CUR / AT+CWJAP_DEF（use_def=1 用 DEF）命令；内部按乐鑫规则转义并在发送后清零。
 */
int wifi_setup_at_cwjap(wifi_setup_at_t *at, int use_def, const char *ssid, const char *pwd,
                        uint32_t now_ms, uint32_t timeout_ms);

/*
 * 构造并发送 AT+CWSAP_CUR/DEF="<ssid>","<pwd>",<ch>,<ecn>（use_def=1 用 CWSAP_DEF，写入模块默认热点配置）；
 * 内部转义并清零。CWSAP_DEF 用于切 AP 模式前预置受保护默认热点，避免固件短暂启用出厂开放 AP。
 */
int wifi_setup_at_cwsap_ex(wifi_setup_at_t *at, int use_def, const char *ssid, const char *pwd,
                           int ch, int ecn, uint32_t now_ms, uint32_t timeout_ms);

/* 等价于 wifi_setup_at_cwsap_ex(at, 0, ...)：设置当前（CUR）热点参数。 */
int wifi_setup_at_cwsap(wifi_setup_at_t *at, const char *ssid, const char *pwd,
                        int ch, int ecn, uint32_t now_ms, uint32_t timeout_ms);

/*
 * 显式长度发送（多连接）：AT+CIPSEND=<link>,<len>\r\n → 等 '>' → 发 data → 等 SEND OK。
 * data 缓冲须在 on_cmd_done 或 abort 前持续有效。
 */
int wifi_setup_at_send(wifi_setup_at_t *at, uint8_t link_id, const uint8_t *data, size_t len,
                       uint32_t now_ms, uint32_t timeout_ms);

/* 按乐鑫 AT 字符串规则转义 \ " ,；拒绝含 <0x20 或 0x7F 控制字符的输入（复用语义，独立实现）。 */
int wifi_setup_at_escape(const char *src, char *dst, size_t dst_cap, size_t *out_len);

#endif /* WIFI_SETUP_AT_H */
