/*
 * wifi_setup_http.h —— 手机配网页轻量 HTTP 解析 / 表单校验 / 响应头生成（纯 C，无 HAL/RTOS/动态分配）。
 *
 * 依据 docs/04 附录 wifi-setup-draft 与 docs/26 §4：
 *   - 仅 AP 热点侧提供；只服务一个活动表单连接（由上层保证）。
 *   - 请求重组：头部上限 1536 B、正文上限 768 B、完整请求超时 5 s。
 *   - 拒绝：重复头部字段、Transfer-Encoding/分块、POST 缺 Content-Length、超长。
 *   - Host 仅 192.168.4.1（可 :80）；若有 Origin 仅接受本页来源。
 *   - POST 仅 application/x-www-form-urlencoded；按表单规则解码一次，保留空格与前导零。
 *   - 字段白名单：token/mode/host/port（configure）/ ssid/password（replace），/cancel 仅 token。
 *   - host 为单播 IPv4 规范格式（拒绝 0.x/127.x/224+/255.255.255.255、前导零）；
 *     port 为 1..65535 十进制；SSID 1..32 UTF-8 字节；WPA2 口令 8..63 可打印 ASCII。
 *   - 只做协议层校验；token 一次性、窗口、keep 需旧配置等业务判定由 wifi_setup 主状态机完成。
 *
 * 本模块不保存/不打印口令；请求正文解析后存入结构体，调用方使用后由上层清零。
 */
#ifndef WIFI_SETUP_HTTP_H
#define WIFI_SETUP_HTTP_H

#include <stddef.h>
#include <stdint.h>

#define WSHP_HEAD_MAX        1536u  /* 请求头部字节上限 */
#define WSHP_BODY_MAX        768u   /* 请求正文字节上限 */
#define WSHP_TIMEOUT_MS      5000u  /* 完整请求接收超时 */
#define WSHP_VALUE_MAX       96u    /* 单个表单字段解码后最大字节数 */

typedef enum
{
    WSHP_METHOD_NONE = 0,
    WSHP_METHOD_GET = 1,
    WSHP_METHOD_POST = 2
} wshp_method_t;

typedef enum
{
    WSHP_STATE_HEAD = 0,
    WSHP_STATE_BODY = 1,
    WSHP_STATE_DONE = 2,
    WSHP_STATE_ERROR = 3
} wshp_state_t;

typedef struct
{
    /* 请求行 */
    wshp_method_t method;
    char path[16];

    /* 关键头部（已校验前的原始值） */
    char host_header[48];
    char origin[64];
    uint8_t have_origin;

    /* configure 表单字段（保留原始解码值，含前导零/空格） */
    char token[WSHP_VALUE_MAX];
    uint8_t has_token;
    char mode[8];
    uint8_t has_mode;
    char gw_host[16];       /* 表单 host 字段：网关 IPv4 */
    uint8_t has_gw_host;
    char port_str[8];
    uint8_t has_port;
    char ssid[40];          /* 最多 32 字节 + 余量 */
    uint8_t has_ssid;
    char password[WSHP_VALUE_MAX];  /* 最多 63 字节 + 余量 */
    uint8_t has_password;
} wshp_request_t;

typedef struct
{
    char     head[WSHP_HEAD_MAX + 1u];
    size_t   head_len;
    char     body[WSHP_BODY_MAX + 1u];
    size_t   body_len;
    size_t   content_length;
    uint8_t  has_content_length;
    wshp_state_t state;
    int      status;        /* 完成后：0 正常；>=400 的错误码（用于延时响应） */
    uint32_t start_ms;
    uint8_t  started;
} wifi_setup_http_parser_t;

typedef struct
{
    void *user;
    /* 每个完整请求解析完成后的回调：req 为已解析结构（后续由 wifi_setup 处理并清零）。 */
    void (*on_request)(void *user, const wshp_request_t *req);
    /* 请求接收阶段出错（超长/畸形），status 为 400/413；上层据此关闭连接。 */
    void (*on_error)(void *user, int status);
} wifi_setup_http_cb_t;

typedef struct
{
    wifi_setup_http_parser_t parser;
    wifi_setup_http_cb_t     cb;
    uint8_t                  locked;   /* 已服务一个连接，后续拒绝 */
} wifi_setup_http_t;

/* 初始化。cb 可为 NULL（则只用 feed/parse 手动驱动）。 */
void wifi_setup_http_init(wifi_setup_http_t *http, const wifi_setup_http_cb_t *cb, void *user);

/* 复位解析器以接收下一个请求（同一连接 keep 场景，本模块默认单请求）。 */
void wifi_setup_http_reset(wifi_setup_http_t *http);

/*
 * 喂入 HTTP 原始字节。返回：0=仍需更多，1=一个完整请求已接收完毕，-1=接收错误（状态码见 parser.status）。
 * 完成/错误时若配置了回调会触发 on_request/on_error。
 */
int wifi_setup_http_feed(wifi_setup_http_t *http, const uint8_t *data, size_t len, uint32_t now_ms);

/*
 * 在 feed 返回 1 后调用：解析请求行/头部/表单并做协议层校验。
 * 返回 0 成功；否则返回 HTTP 状态码（400/403/413）。成功时 out 填好。
 */
int wifi_setup_http_parse(wifi_setup_http_t *http, wshp_request_t *out);

/* 生成响应头（含状态行、Content-Type、Content-Length、Cache-Control: no-store、Connection: close）。 */
size_t wifi_setup_http_build_head(char *dst, size_t cap, int status,
                                  const char *content_type, size_t content_length);

/* 状态码 → 原因短语。 */
const char *wifi_setup_http_reason(int status);

/* 校验并解析规范单播 IPv4（拒绝前导零/0.x/127.x/224+/255.255.255.255）。成功返回 0。 */
int wifi_setup_http_parse_ipv4(const char *s, uint8_t out[4]);

/* 校验并解析端口 1..65535 十进制（拒绝前导零/符号/非数字）。成功返回 0。 */
int wifi_setup_http_parse_port(const char *s, uint16_t *out);

/*
 * 校验 SSID：1..32 个 UTF-8 字节，拒绝 NUL/CR/LF/控制字符与非法 UTF-8 编码。成功返回 0。
 * 校验 WPA2 口令：8..63 个可打印 ASCII (0x20..0x7E)。成功返回 0。
 */
int wifi_setup_http_validate_ssid(const char *s);
int wifi_setup_http_validate_password(const char *s);

#endif /* WIFI_SETUP_HTTP_H */
