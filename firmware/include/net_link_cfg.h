#ifndef NET_LINK_CFG_H
#define NET_LINK_CFG_H

/*
 * 本地受控联网配置（01 独占；仅由本地维护/烧录注入，禁止网页/手机下发）。
 *
 * 默认空配置：net_link_boot() 返回 -1，不发送任何 AT 命令、不联网、不报成功。
 * 实板联调前在本地新建 firmware/include/net_link.local.h（已被 .gitignore 的
 * *.local.h 忽略，禁止提交口令），写入：
 *   #define NET_LINK_SSID               "your-ssid"
 *   #define NET_LINK_PWD                "your-password"
 *   #define NET_LINK_HOST               "192.168.1.100"
 *   #define NET_LINK_PORT               9000
 *   #define NET_LINK_RETRY_MIN_MS       3000
 *   #define NET_LINK_RETRY_MAX_MS       30000
 * 并以 Keil 预定义 NET_LINK_HAVE_LOCAL_CFG 重新构建：
 *   tools/build-keil.ps1 -Rebuild -ExtraDefines "LOCK_INTEG NET_LINK_HAVE_LOCAL_CFG"
 * 或直接使用 tools/build-keil.ps1 的 -ExtraDefines LOCK_INTEG 时，在 uvprojx 预定义里加。
 * 状态/日志/计数绝不包含口令。
 */
#ifdef NET_LINK_HAVE_LOCAL_CFG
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
