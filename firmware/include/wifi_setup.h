/*
 * wifi_setup.h —— 联网电子锁手机配网主状态机（v0.5.0 / P1）。
 *
 * 纯 C、非阻塞、无 HAL/RTOS/动态分配。独占 USART3 的临时配网窗口编排：
 *   - KEY3(PE4，低有效，bsp_keys_read_raw() bit3) 长按满 5 s 触发（独立采样消抖，只关心 bit3）。
 *   - 从长按确认起计时 300 s 配网窗口（重试不续期）。
 *   - AP 建链（D1 500ms 慢闪）→ HTTP 就绪（D1 125ms 快闪）→ 收表单 → 试连（慢闪）→ 固化 → 退出（D1 灭）。
 *   - 独占权切换：进入配网前 on_owner(SETUP)（01 先 net_esp_sta_stop()），结束后 on_owner(STA) 交还
 *     USART3 并回填最新网关 host/port/network_configured，供 01 重建 net_esp_sta_cfg。
 *
 * 行为与安全依据：docs/26 §1~§5、docs/04 附录 wifi-setup-draft、docs/07。
 *   - AP 热点凭据由 01 本地受控预置；未预置或非法、或 RNG 缺失/失败 → 拒绝启动（fail-closed），不退化开放热点。
 *   - token 每窗口一次性随机（经注入 RNG 生成 hex），不写日志。
 *   - 不得通过配网触发开锁/读凭据/改证书/改网关认证规则；本模块不产生任何开锁调用。
 */
#ifndef WIFI_SETUP_H
#define WIFI_SETUP_H

#include <stddef.h>
#include <stdint.h>
#include "wifi_setup_at.h"
#include "wifi_setup_http.h"
#include "wifi_setup_store.h"

#define WIFI_SETUP_HOLD_MS        5000u
#define WIFI_SETUP_KEY_DEBOUNCE_MS 20u
#define WIFI_SETUP_WINDOW_MS      300000u
#define WIFI_SETUP_TOKEN_HEX_LEN  32u     /* 16 字节随机 → 32 hex */
#define WIFI_SETUP_RESP_HEAD_MAX  384u    /* 响应头/简单响应缓冲（固定小缓冲，不再整页缓存） */
#define WIFI_SETUP_SEND_CHUNK     512u    /* 流式发送分块（须在 AT 异步发送期间保持有效；兼顾 RAM 余量） */

typedef enum
{
    WIFI_SETUP_OWNER_STA = 1,
    WIFI_SETUP_OWNER_SETUP = 2
} wifi_setup_owner_t;

typedef enum
{
    WIFI_SETUP_RESULT_NONE = 0,
    WIFI_SETUP_RESULT_NEW_SAVED = 1,       /* 新 WiFi + 网关均已固化 */
    WIFI_SETUP_RESULT_GATEWAY_SAVED = 2,   /* 仅网关已保存（keep 或只改网关） */
    WIFI_SETUP_RESULT_EEPROM_FAILED = 3,   /* ESP 已写入但网关未保存（EEPROM 失败） */
    WIFI_SETUP_RESULT_CANCELLED = 4,
    WIFI_SETUP_RESULT_TIMEOUT = 5,
    WIFI_SETUP_RESULT_AP_FAILED = 6,
    WIFI_SETUP_RESULT_TRIAL_FAILED = 7,    /* 试连失败（窗口未过会重开热点，一般非终态） */
    WIFI_SETUP_RESULT_CLEANUP_FAILED = 8   /* 收尾/复位未被确认（ESP 无响应），不得报为正常完成 */
} wifi_setup_result_t;

/* ---- KEY3 长按判定（独立采样消抖 + 长按锁存）---- */
typedef struct
{
    uint32_t hold_ms;
    uint32_t debounce_ms;
    uint8_t  last_raw;
    uint8_t  stable_pressed;
    uint8_t  triggered;
    uint32_t last_change_ms;
    uint32_t press_ms;
    uint8_t  initialized;
} wifi_setup_key_t;

void wifi_setup_key_init(wifi_setup_key_t *k, uint32_t hold_ms, uint32_t debounce_ms);
/* 每个采样周期（建议 10 ms）调用，pressed=1 表示键按下（低有效已取反）。满 hold 触发一次返回 1。 */
int  wifi_setup_key_update(wifi_setup_key_t *k, int pressed, uint32_t now_ms);

/*
 * KEY3 极性辅助：bsp_keys_read_raw() 已把“按下(低电平)”转换为对应位为 1，
 * 故 KEY3(bit3) 按下的判据是 (raw & 0x08u) != 0u。01 应以本函数结果作为 pressed 传入
 * wifi_setup_key_sample()，避免写成 ==0 的极性错误。
 */
int  wifi_setup_key3_pressed(uint32_t raw_keys);

/* ---- D1 指示节奏 ---- */
typedef enum
{
    WIFI_SETUP_D1_OFF = 0,     /* 常灭 */
    WIFI_SETUP_D1_SLOW = 1,    /* 500 ms 亮/灭（准备热点或试连） */
    WIFI_SETUP_D1_FAST = 2,    /* 125 ms 亮/灭（热点+HTTP 就绪） */
    WIFI_SETUP_D1_FAULT = 3    /* 3 短闪停 1 秒，重复 2 组后常灭 */
} wifi_setup_d1_mode_t;

/* 给定模式与自模式开始的 elapsed（ms），返回 D1 应输出电平（1=点亮）。 */
int wifi_setup_d1_output(wifi_setup_d1_mode_t mode, uint32_t elapsed_ms);
/* 故障序列是否已播放完毕（2 组）。 */
int wifi_setup_d1_fault_done(uint32_t elapsed_ms);

typedef struct
{
    const char *ap_ssid;       /* 设备热点名 SmartLock-XXXX（1..32 字节） */
    const char *ap_password;   /* 独立热点密码（8..63 可打印 ASCII） */
    void       *user;
    int  (*write)(void *user, const uint8_t *data, size_t len);   /* 向 USART3 发送 */
    void (*on_owner)(void *user, int owner);                     /* 独占权切换通知 */
    void (*on_done)(void *user, int result);                     /* 配网结束结果通知 */
    int  (*rng)(void *user, uint8_t *buf, size_t len);           /* 随机源，返回 0 成功 */
    void (*led_set)(void *user, int on);                         /* D1 控制（on=1 点亮） */
    const at24c02_bus_t *store_bus;
    void *store_ctx;
    uint8_t store_confirmed;   /* 24C02 分区已确认才允许读写 */
} wifi_setup_cfg_t;

typedef enum
{
    WS_PHASE_IDLE = 0,       /* 监控 KEY3；USART3 归网络组 */
    WS_PHASE_AP_BUILD = 1,   /* 建 AP + HTTP 服务 */
    WS_PHASE_READY = 2,      /* 就绪，等服务表单 */
    WS_PHASE_SENDING = 3,    /* 正在分块发送 HTTP 响应 */
    WS_PHASE_TRIAL = 4,      /* 试连（STA） */
    WS_PHASE_COMMIT = 5,     /* 固化 DEF + 写 EEPROM */
    WS_PHASE_CLEANUP = 6,    /* 关闭/恢复/交还 */
    WS_PHASE_FAULT = 7,      /* AP 建链失败：故障闪灯后退出 */
    WS_PHASE_DONE = 8
} ws_phase_t;

typedef struct
{
    wifi_setup_at_t    at;
    wifi_setup_http_t  http;
    wifi_setup_store_t store;
    wifi_setup_key_t   key;
    wifi_setup_cfg_t   cfg;

    ws_phase_t phase;
    wifi_setup_result_t result;

    char     ap_ssid[40];
    char     ap_pwd[80];
    char     token[WIFI_SETUP_TOKEN_HEX_LEN + 1u];
    uint8_t  token_valid;
    uint8_t  token_used;

    uint32_t window_deadline_ms;
    uint32_t trigger_ms;
    uint32_t hold_until_ms;      /* RST 后等待模块重启的保持截止 */
    uint8_t  hold_active;

    /* 命令步进 */
    uint8_t  waiting;
    uint8_t  at_done;
    uint8_t  at_ok;
    int      step_idx;
    uint8_t  step_reissued;
    char     query_text[320];
    char     sta_ip[24];

    /* 待提交表单 */
    uint8_t  pending_mode_keep;   /* 1=keep 仅改网关，0=replace */
    char     pending_ssid[40];
    char     pending_pw[80];
    uint8_t  pending_ip[4];
    uint16_t pending_port;

    /* HTTP 客户端与响应发送 */
    uint8_t  client_link;
    uint8_t  have_client;
    uint8_t  busy_client;         /* 已有活动表单连接 */
    uint32_t conn_start_ms;       /* 当前请求开始时间（用于 5 s 超时） */
    /*
     * 响应流式发送（RAM 预算）：resp_head 仅存响应头（简单响应时头+正文同处此缓冲，resp_head_len=0）；
     * 页面正文不整页缓存，发送时按 resp_off 用 wifi_setup_page_render_range() 渲染进 resp_chunk_buf。
     */
    char     resp_head[WIFI_SETUP_RESP_HEAD_MAX];
    size_t   resp_head_len;       /* >0：头部长度，其后为页面流；0：resp_len 全部在 resp_head 内 */
    size_t   resp_len;
    size_t   resp_off;
    char     resp_chunk_buf[WIFI_SETUP_SEND_CHUNK];
    uint8_t  resp_link;
    uint8_t  resp_active;
    uint8_t  pending_action;      /* 0=none,1=configure,2=cancel */
    uint8_t  link_closing;        /* 正在 CIPCLOSE 当前链接 */

    /* 结果回填 */
    char     out_gateway_host[16];
    uint16_t out_gateway_port;
    uint8_t  out_network_configured;
    uint8_t  out_have_gateway;

    /* D1 计量 */
    wifi_setup_d1_mode_t d1_mode;
    uint32_t d1_t0;
    int      d1_last;

    uint8_t  seq_retry;
    uint32_t now_ms;
    char     last_result[64];
    uint8_t  have_old_config;
    uint8_t  old_ip[4];
    uint16_t old_port;
    uint8_t  http_ready;
    size_t   resp_chunk;
    uint8_t  resp_closing;
    uint8_t  committing;      /* 已进入固化(DEF)阶段：窗口中途到期也须有界收尾 */
    uint8_t  cleanup_fail;    /* 收尾/复位任一命令未确认 */
} wifi_setup_t;

/* 初始化并校验注入（ap 凭据/RNG 缺失或非法返回非 0，拒绝启动）。 */
int wifi_setup_init(wifi_setup_t *ws, const wifi_setup_cfg_t *cfg);

/* 喂入 USART3 原始字节（仅在配网窗口、owner=SETUP 时由 01 调用）。 */
void wifi_setup_feed(wifi_setup_t *ws, const uint8_t *data, size_t len, uint32_t now_ms);

/* 周期推进（建议 10~50 ms）。内部处理 KEY3、D1、AT 步进、HTTP、试连、超时。 */
void wifi_setup_loop(wifi_setup_t *ws, uint32_t now_ms);

/* 显式喂入 KEY3 采样（pressed=1 表示按下）；便于 01 从 Input 任务调用并单测。 */
void wifi_setup_key_sample(wifi_setup_t *ws, int pressed, uint32_t now_ms);

/* 主动中止配网（外部请求，例如系统关机/维护）。 */
void wifi_setup_abort(wifi_setup_t *ws, uint32_t now_ms);

ws_phase_t wifi_setup_phase(const wifi_setup_t *ws);

/* 取最新网关结果（退出后供 01 重建 net_esp_sta_cfg）。返回 1 表示有可用网关。 */
int wifi_setup_get_gateway(const wifi_setup_t *ws, char *host, size_t host_cap,
                           uint16_t *port, uint8_t *network_configured);

#endif /* WIFI_SETUP_H */
