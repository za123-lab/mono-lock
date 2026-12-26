/*
 * net_board_port —— 板端联网链路总装（供 01 在 Net 任务接入，可独立集成）。
 *
 * 组合：net_time（bsp_rtc + BKP DR1 可信标记）
 *       + net_esp_sta（USART3/ESP-01 STA + 网关 TCP）
 *       + net_tls（Mbed TLS 3.6.8 TLS 1.3 双向认证）
 *       + net_board（v6 HELLO/SYNC/STAT/AUTH/SETPW 及管理指令）
 *       + net_auth（管理口令 PBKDF2 校验）
 *
 * 01 接线约定（详见 docs/40 §5）：
 *   1) 在调度器启动后、Net 任务开始前调用一次 net_board_port_set_hooks(&hooks)，
 *      提供 lock_integ 快照/事件窗口/录卡 UID/远程开锁入口（hooks 各函数由 01 提供，
 *      见 docs/40 给出的 lock_integ.c 追加片段）；
 *   2) 调用 net_board_port_init()；返回非 0 表示未配对（NET_PROVISION_LOCAL 未开启）
 *      或配置/证书非法，不得继续联网；
 *   3) Net 任务每 10..50 ms 调用 net_board_port_loop(now_ms)（非阻塞）；
 *   4) 本模块独占 USART3（PB10/PB11）用于 ESP-01；生产构建中 M2_ESP 调试控制台
 *      不得同时读取/写入 USART3；USART3 RX DMA 服务由本模块每拍调用 bsp_usart3_service()；
 *   5) 本地维护校时入口：net_board_port_time_calibrate_local(unix_sec)；
 *      退出/重配网：net_board_port_stop(now_ms)。
 */
#ifndef NET_BOARD_PORT_H
#define NET_BOARD_PORT_H

#include <stdint.h>
#include <stddef.h>

#include "lock_event_window.h"

typedef struct
{
    void *ctx;
    /* STAT 快照：0=成功；写 state(0..8)/cards/fps。 */
    int (*stat)(void *ctx, uint8_t *state, uint16_t *cards, uint16_t *fps);
    /* PWINFO：0=成功，*user_id=0 未绑定。 */
    int (*pw_info)(void *ctx, uint32_t *user_id);
    int (*cards_count)(void *ctx, uint16_t *count);
    int (*fpcnt)(void *ctx, uint16_t *count);
    /* 事件窗口实例（由 01 提供 &s_evwin；NULL 时 SYNC 回放 0 条）。 */
    lock_event_window_t *evwin;
    /* 最近一次录卡成功 UID（CARDADD 终态事件用）；0=成功，写 uid/uid_len(4/7/10)。 */
    int (*last_uid)(void *ctx, uint8_t *uid, uint8_t *len);
    /* 远程开锁共享入口（校验会话守卫并触发一次 U 路径）；0=已受理，负值错误。 */
    int (*remote_unlock)(void *ctx, uint32_t session_id);
} net_board_port_hooks_t;

/* 设置 01 提供的集成钩子（必须在 init 前调用；NULL 表示清除）。 */
void net_board_port_set_hooks(const net_board_port_hooks_t *hooks);

/* 初始化：读取本地配对配置（net_provision.local.h），初始化时间/RTC/ESP/TLS/板端会话。
 * 0=成功；-1=未配对或配置非法；-2=时间/RTC 初始化失败。 */
int net_board_port_init(void);

/* 周期推进（建议 10..50 ms）：驱动 USART3 RX、ESP STA、TLS 握手、v6 会话与重连。 */
void net_board_port_loop(uint32_t now_ms);

/* 01 若自行读取 USART3，可改由 01 把字节喂入；默认 loop 自行读取（二者不要同时用）。 */
void net_board_port_feed_esp(const uint8_t *data, size_t len, uint32_t now_ms);

/* 本地维护可信校时（写 RTC + BKP DR1 标记 + 同步 lock_integ 时钟）；0=成功。 */
int net_board_port_time_calibrate_local(uint32_t unix_sec);

/* 主动停止联网（断开 TCP/清会话；不擦除配对配置）。 */
void net_board_port_stop(uint32_t now_ms);

/* 状态查询（诊断/测试）。 */
int net_board_port_online(void);
int net_board_port_ready(void);
uint32_t net_board_port_last_error(void);

#endif /* NET_BOARD_PORT_H */
