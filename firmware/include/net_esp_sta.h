#ifndef NET_ESP_STA_H
#define NET_ESP_STA_H

#include <stdint.h>
#include <stddef.h>
#include "esp_at.h"

/*
 * ESP-01（ESP8266 AT 1.2.0.0）STA 自动联网 + 网关 TCP 建链状态机（v0.4.0 / N1）。
 *
 * 定位：
 *   - 纯 C、非阻塞，不直接碰 HAL/RTOS；由 01 在任务循环中调用 net_esp_sta_loop()，
 *     串口 RX 字节经 net_esp_sta_feed() 喂入（USART3 由 01 现有接线/BSP 提供）；
 *   - 只建立到网关的 TCP 字节通道（ESP-01 只搬二进制流），不做 TLS；
 *     TLS 1.3 双向认证与 v6 会话必须由上层在 ONLINE 之后完成（docs/04 §1、docs/26）；
 *   - 已有合法网络配置时：CIFSR 已拿到 STA IP 则跳过 CWJAP，直接 CIPSTART；
 *     否则用注入的 SSID/口令 CWJAP 入网，再 CIFSR 取 IP 后 CIPSTART；
 *   - 失败按 retry_min..retry_max 退避重试；串口/TCP 断开回退重建；不依赖手机配网。
 *
 * 安全边界：
 *   - 不打印/不保存口令副本（只引用调用方 cfg，发送时由 esp_at 驱动构造并清零临时缓冲）；
 *   - 本模块不发送 v6 业务帧，TLS 未就绪前上层不得通过 net_esp_sta_send() 发送明文业务数据。
 */

typedef enum
{
    NET_ESP_STA_IDLE = 0,
    NET_ESP_STA_PROBING,      /* AT / ATE0 / GMR */
    NET_ESP_STA_CONFIGURING,  /* CWMODE=1 / CIPMUX=0 / CIPMODE=0 / CIPDINFO=0 */
    NET_ESP_STA_CHECKING_IP,  /* CIFSR：判断是否已有合法 STA IP */
    NET_ESP_STA_JOINING,      /* CWJAP：加入配置的 Wi-Fi */
    NET_ESP_STA_GETTING_IP,   /* CWJAP 成功后 CIFSR 取 IP */
    NET_ESP_STA_TCP,          /* CIPSTART：连接网关 TCP 端口 */
    NET_ESP_STA_ONLINE,       /* TCP 字节通道已连通（上层继续 TLS + HELLO/SYNC/STAT） */
    NET_ESP_STA_BACKOFF,      /* 退避等待后重试 */
    NET_ESP_STA_ERROR         /* 配置非法，需重新注入合法配置 */
} net_esp_sta_state_t;

typedef struct
{
    const char *ssid;              /* 1..31 字节，非空（use_esp_cred=1 时可为 "" 占位） */
    const char *password;          /* 8..64 字节（WPA2）或 ""（开放网络；use_esp_cred=1 时可为 ""） */
    const char *gateway_host;      /* 1..63 字节，网关 IPv4/主机名（由本地受控配置注入） */
    uint16_t    gateway_port;      /* 1..65535 */
    uint32_t    retry_min_ms;      /* >= 1000，例如 3000 */
    uint32_t    retry_max_ms;      /* >= retry_min_ms，例如 30000 */
    /*
     * 1=v0.5.0 手机配网后模式：路由器 WiFi 凭据只存于 ESP 自身 Flash（CWJAP_DEF+CWAUTOCONN），
     *   STM32 不再持有/下发 CWJAP；状态机只等 ESP 自动入网（CIFSR 取到非零 STA IP）后直连网关 TCP。
     *   此模式下 CHECKING_IP 无 IP 时按 retry_min_ms 周期重查，不进入 JOINING、不下发口令。
     * 0=传统本地注入凭据模式（v0.4.0 行为，保持不变）。
     */
    uint8_t     use_esp_cred;
    /*
     * 仅传统模式（use_esp_cred=0）有效：首次 CIFSR 无 IP 时先按 retry_min_ms 周期等待
     * ESP 自身 Flash 凭据自动入网（null..）的宽限次数（0=旧行为立即 CWJAP）。
     * 用于“换网后断电重启”：ESP Flash 已存新 WiFi，先等其自动连上；宽限用完仍无 IP
     * 才回退下发本地编译配置的 SSID/口令（原有网络恢复）。
     */
    uint8_t     esp_grace_retries;
} net_esp_sta_cfg_t;

typedef struct
{
    void *user;
    /* 向 USART3 发送原始字节；返回 0 成功。由 01 绑定现有 bsp_usart3_send/环形缓冲。 */
    int (*write)(void *user, const uint8_t *data, size_t len);
    /* 状态变化通知（可为 NULL）。 */
    void (*on_state)(void *user, net_esp_sta_state_t state);
    /* 取得 STA IP 通知（可为 NULL）。 */
    void (*on_ip)(void *user, const char *ip);
    /* TCP 已连通/已断开通知（可为 NULL）。 */
    void (*on_tcp)(void *user, int connected);
    /* 来自 +IPD 的 TCP 二进制载荷，原样交给上层 TLS/v6（可为 NULL，未消费字节由驱动计 dropped）。 */
    size_t (*on_rx)(void *user, const uint8_t *data, size_t len);
    /* 上层 net_esp_sta_send() 的异步结果通知（SEND OK=1，失败/超时=0；可为 NULL）。 */
    void (*on_tx_done)(void *user, int ok);
    /* 可选诊断：ESP 普通文本行观测（不含 +IPD 二进制；可为 NULL，默认不启用）。 */
    void (*on_line)(void *user, const char *line);
} net_esp_sta_cb_t;

typedef struct
{
    esp_at_t           esp;
    net_esp_sta_cfg_t  cfg;
    net_esp_sta_cb_t   cb;
    net_esp_sta_state_t state;
    uint8_t            step;
    uint8_t            waiting;      /* 有在途 AT 命令，等待 on_cmd_done */
    uint8_t            cmd_done;     /* 本轮命令已结束 */
    esp_cmd_res_t      last_res;
    uint8_t            link_lost;    /* 收到 TCP CLOSED / WIFI DISCONNECT */
    uint8_t            grace_left;   /* 传统模式 ESP 自动入网宽限剩余次数 */
    uint32_t           retry_ms;
    uint32_t           next_retry_ms;
} net_esp_sta_t;

/* 初始化；失败返回非 0（配置非法或参数为空），不启动任何网络动作。 */
int net_esp_sta_init(net_esp_sta_t *sta, const net_esp_sta_cfg_t *cfg, const net_esp_sta_cb_t *cb);

/* 喂入 USART3 收到的原始字节（AT 文本 + +IPD 二进制），由 01 串口接收路径调用。 */
void net_esp_sta_feed(net_esp_sta_t *sta, const uint8_t *data, size_t len, uint32_t now_ms);

/* 周期推进（建议 10..50 ms 调用一次）；非阻塞，内部推进 AT 步骤与超时/退避。 */
void net_esp_sta_loop(net_esp_sta_t *sta, uint32_t now_ms);

/* 当前状态 / 已取得 STA IP（无 IP 返回 ""）。 */
net_esp_sta_state_t net_esp_sta_state(const net_esp_sta_t *sta);
const char *net_esp_sta_ip(const net_esp_sta_t *sta);

/* 仅 ONLINE 时向 TCP 发送二进制数据（上层 TLS 记录）；非 ONLINE 或忙返回非 0。 */
int net_esp_sta_send(net_esp_sta_t *sta, const uint8_t *data, size_t len,
                     uint32_t now_ms, uint32_t timeout_ms);

/* 主动断开并回到 IDLE（01 在维护/重配网时调用）。 */
void net_esp_sta_stop(net_esp_sta_t *sta, uint32_t now_ms);

#endif /* NET_ESP_STA_H */
