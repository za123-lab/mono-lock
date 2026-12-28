#ifndef NET_LINK_CFG_H
#define NET_LINK_CFG_H

/*
 * 网络配置来源（v0.5.0 / P1 路线 A；见 docs/41）。
 *
 * 目标：编译期不再写死 WiFi/网关，运行时配置来自持久化存储：
 *   - WiFi SSID/密码：仅存 ESP Flash（CWJAP_DEF + CWAUTOCONN=1），STM32 不存明文口令；
 *   - 网关 IP/端口 + network_configured：存 AT24C02 0x80..0xBF（wifi_setup_store）。
 * 启动与配网退出恢复由 net_prov_policy 依据 24C02 记录决策（见 net_board_port.c）：
 * 有记录→ESP 凭据 + 记录网关；无记录→离线等配网。
 *
 * 本头中的 NET_LINK_SSID/PWD/HOST/PORT 默认全部为空/0，仅用于“本地受控调试注入”，
 * 且必须先定义 NET_LINK_USE_LOCAL_CFG 才会 #include 未入库的 net_link.local.h。
 * 默认构建（不定义 NET_LINK_USE_LOCAL_CFG——包括集成构建只定义 NET_LINK_HAVE_LOCAL_CFG 的情形）
 * 下这些宏为空，net_board_port 绝不把它们当作联网兜底：无 24C02 记录即离线。
 *
 * 调试注入（仅在受控调试时，默认关闭）：本地新建 firmware/include/net_link.local.h
 * （.gitignore 的 *.local.h，禁止提交口令），写入 NET_LINK_SSID/NET_LINK_PWD/NET_LINK_HOST/
 * NET_LINK_PORT 等，并以 -DNET_LINK_USE_LOCAL_CFG 重新构建。状态/日志/计数绝不包含口令。
 */
#ifdef NET_LINK_USE_LOCAL_CFG
#include "net_link.local.h"
#endif

#ifndef NET_LINK_SSID
#define NET_LINK_SSID ""
#endif
#ifndef NET_LINK_PWD
#define NET_LINK_PWD ""
#endif
#ifndef NET_LINK_HOST
#define NET_LINK_HOST ""
#endif
#ifndef NET_LINK_PORT
#define NET_LINK_PORT 0u
#endif
#ifndef NET_LINK_RETRY_MIN_MS
#define NET_LINK_RETRY_MIN_MS 3000u
#endif
#ifndef NET_LINK_RETRY_MAX_MS
#define NET_LINK_RETRY_MAX_MS 30000u
#endif

#endif /* NET_LINK_CFG_H */
