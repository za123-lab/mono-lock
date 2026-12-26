#ifndef NET_LINK_H
#define NET_LINK_H

#include <stddef.h>
#include <stdint.h>
#include "net_esp_sta.h"

/*
 * 01 独占 ESP-01 桥接层（仅 LOCK_INTEG 构建；与 M2_ESP 互斥：同一 USART3 所有者）。
 *
 * - 静态持有 net_esp_sta_t；cb.write -> bsp_usart3_send；USART3 RX 原始字节
 *   （bsp_usart3_read）-> net_esp_sta_feed，不改换行/不过滤。
 * - 不解析/不改写 AT 响应与 TLS 字节；+IPD 载荷经 on_rx 原样交给上层 TLS 适配层。
 * - 配置来自本地受控注入（net_link_cfg.h / 未入库 net_link.local.h），禁止网页/手机下发；
 *   本模块状态/日志不含口令。
 */

typedef struct
{
    void *user;
    /* TCP 已通(1)（net_esp_sta 进入 ONLINE 后通知，回调内可直接 net_link_tcp_send）；
     * 已断开(0)：断连/退避/stop/配网接管时通知，上层必须清空 TLS/v6 会话与待决。 */
    void (*on_tcp)(void *user, int connected);
    /* 收到 TCP 原始字节（TLS 记录通道，原样）；返回已消费字节数（<len 表示丢弃余量）。 */
    size_t (*on_rx)(void *user, const uint8_t *data, size_t len);
    /* 可选：STA 状态变化（脱敏，无口令）。 */
    void (*on_state)(void *user, net_esp_sta_state_t state);
    /* 可选：TCP 载荷发送完成（SEND OK=1，失败/超时=0）。 */
    void (*on_tx_done)(void *user, int ok);
} net_link_tls_t;

/* 观测计数（J-Link/串口/测试）。 */
extern volatile uint32_t g_net_link_rx_bytes;      /* USART3 原始 RX 字节 */
extern volatile uint32_t g_net_link_feed_bytes;    /* 送入 net_esp_sta_feed 的字节 */
extern volatile uint32_t g_net_link_rx_to_tls;     /* 已交付上层 TLS 的 TCP 载荷字节 */
extern volatile uint32_t g_net_link_rx_unbound;    /* 无上层/未消费而丢弃的 TCP 或 RX 字节 */
extern volatile uint32_t g_net_link_tcp_tx_accept; /* net_link_tcp_send 被受理次数 */
extern volatile uint32_t g_net_link_tcp_tx_deny;   /* 未 ONLINE/配网/参数非法拒绝次数 */
extern volatile uint32_t g_net_link_tcp_tx_ok;     /* SEND OK 完成次数 */
extern volatile uint32_t g_net_link_tcp_tx_fail;   /* 发送失败/超时次数 */
extern volatile uint32_t g_net_link_tcp_up_count;  /* on_tcp(1) 通知次数 */
extern volatile uint32_t g_net_link_tcp_down_count;/* on_tcp(0) 通知次数 */
extern volatile uint32_t g_net_link_sta_err;       /* 配置/状态机初始化失败次数 */
extern volatile uint32_t g_net_link_upper_clear;   /* 上层会话清理（撤销授权/清 TLS）次数 */

/*
 * 启动/配置注入（本地受控）：
 * - net_link_start: 初始化 USART3 + net_esp_sta；cfg 非法返回 -1（不发起联网、不报成功）。
 *   cfg 字符串拷贝到模块静态缓冲，调用方无需保持指针有效。
 * - net_link_boot: 使用 net_link_cfg.h（可被未入库 net_link.local.h 覆盖）本地配置启动；
 *   默认空配置返回 -1。tls 可为 NULL（仅桥接；TCP 载荷计入 rx_unbound 丢弃）。
 */
int net_link_start(const net_esp_sta_cfg_t *cfg, const net_link_tls_t *tls);
void net_link_set_tls(const net_link_tls_t *tls);
int net_link_boot(void);

/*
 * 周期泵：在 Input 任务每 10ms 调用（LOCK_INTEG 下 h1_tasks 已接）。
 * 顺序：bsp_usart3_service -> bsp_usart3_read -> net_esp_sta_feed -> net_esp_sta_loop。
 * 配网模式（07 接管 ESP/USART3）期间直接返回，不消费 RX。
 */
void net_link_loop(uint32_t now_ms);

/* TCP 字节通道（TLS 适配层挂接点；未实现 TLS 时不代表已加密）。 */
int net_link_tcp_up(void);
/* 发送 TCP 原始字节；未 ONLINE/配网/未启动返回 -1（不发送）；0=已受理（异步完成看 on_tx_done）。 */
int net_link_tcp_send(const uint8_t *data, size_t len, uint32_t timeout_ms);

net_esp_sta_state_t net_link_state(void);
const char *net_link_ip(void);

/* ---- 07 手机配网预留（只预留接口，不实现配网协议） ---- */
/* 07 接管前调用：停 STA 状态机、清空 RX、断开上层（清 TLS/v6 会话、取消待决、
 * 撤销设备侧管理授权）；随后 07 可独占 bsp_usart3 操作 ESP。0=成功。 */
int net_link_prov_enter(void);
/* 07 结束配网后调用：退出配网态并重启 STA 状态机恢复联网（同 net_link_restore）。0=成功。 */
int net_link_prov_exit(void);
/* 恢复联网：退出配网态、清上层与 RX、以本地配置重新 net_esp_sta_init（PROBING 起步）。
 * 未启动/配置非法返回 -1（不伪造联网成功）。 */
int net_link_restore(void);
int net_link_prov_active(void);

/* KEY3=PE4（已核，按下为低）、D1=PF9（已核，低有效）预留：
 * 07 负责 4s/5s 计时与配网状态机；本模块只提供已核引脚读写与 5s 长按检测工具。
 * 集成版 Lock 任务不再驱动 D1（PF9 交本预留/07），D2 PF10 保持熄灭。 */
void net_link_prov_gpio_init(void);
int  net_link_prov_key3_down(void);       /* 1=按下 */
void net_link_prov_led(int on);           /* 1=点亮 D1（PF9 低） */
/* 去抖 20ms + 按住满 5s 单次触发（返回 1 仅一次，松开复位）；07 每 ~10ms 调用。 */
int  net_link_prov_key_poll(uint32_t now_ms);

#endif /* NET_LINK_H */
