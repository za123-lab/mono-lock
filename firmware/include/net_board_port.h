/*
 * net_board_port —— 板端联网链路总装（第 42 轮整机集成；仅 LOCK_INTEG 编译）。
 *
 * 组合：01 net_link（USART3 + ESP-01 STA/TCP 唯一所有者）
 *       + net_time（bsp_rtc + BKP DR1 可信时间）
 *       + net_tls（Mbed TLS 3.6.8 TLS 1.3 双向认证）
 *       + net_board（v6 HELLO/SYNC/STAT/AUTH/SETPW 及管理指令）
 *       + net_auth（管理口令 PBKDF2 校验）
 *       + lock_integ 只读快照/事件窗口 + rtos_admin_* 管理投递。
 *
 * 接线：由独立 Net 任务在调度器启动后调用一次 net_board_port_init()，
 * 之后每 10 ms 调用 net_board_port_loop(now_ms)（非阻塞，内部泵 net_link_loop）。
 * 未配对构建（NET_PROVISION_LOCAL 未开启）返回 -1，不联网、不报成功。
 */
#ifndef NET_BOARD_PORT_H
#define NET_BOARD_PORT_H

#include <stdint.h>
#include <stddef.h>

/* 初始化：读取本地配对配置（net_provision.local.h）与联网配置（net_link.local.h），
 * 初始化 RTC/可信时间/ESP 桥接/TLS/v6 会话。0=成功；-1=未配对/配置非法；-2=RTC 失败。 */
int net_board_port_init(void);

/* 周期推进（10 ms）：net_link_loop → 时间同步 → TLS → v6 会话与重连。 */
void net_board_port_loop(uint32_t now_ms);

/* 本地维护可信校时（写 RTC + BKP DR1 标记 + 同步 lock_integ 时钟）；0=成功。 */
int net_board_port_time_calibrate_local(uint32_t unix_sec);

/* 主动停止联网上层（不擦除配对配置；下次需重新 init）。 */
void net_board_port_stop(uint32_t now_ms);

/* 状态查询（诊断/测试）。 */
int net_board_port_online(void);
int net_board_port_ready(void);
uint32_t net_board_port_last_error(void);

#endif /* NET_BOARD_PORT_H */
