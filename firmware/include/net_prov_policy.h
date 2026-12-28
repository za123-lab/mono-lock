/*
 * net_prov_policy.h —— 网络配置来源纯决策（v0.5.0 P1 路线 A，纯 C 无 HAL/RTOS/动态分配）。
 *
 * 依据 docs/41 §5：启动与配网退出恢复都只认 24C02 存储记录，绝不使用编译期写死兜底。
 *   - 有有效记录（magic/version/flags/CRC/seq 通过、network_configured=1、port 非零）
 *       → NET_PROV_LINK_STORE_GW：ESP 自身凭据 + 记录网关（STM32 不下发路由器口令）。
 *   - 无记录 / 分区未确认 / 记录非法 → NET_PROV_LINK_OFFLINE：离线等配网（不下发 CWJAP、不设网关）。
 *
 * 设计取舍：把"记录 → 链接配置"的决策抽成本纯函数，net_board_port.c（依赖 HAL/RTOS）只调用它，
 * 主机测试可直接用假 AT24C02 总线 + 注入 confirmed 对决策断言（OFFLINE / STORE_GW 全路径），
 * 从而在无法主机编译 net_board_port 的情况下仍取得真实证据。
 *
 * 依赖：wifi_setup_store.h（内部用 at24c02_bus_t 抽象，无 HAL 依赖）。
 */
#ifndef NET_PROV_POLICY_H
#define NET_PROV_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include "wifi_setup_store.h"

typedef enum
{
    NET_PROV_LINK_OFFLINE = 0,   /* 无可信记录：离线等配网 */
    NET_PROV_LINK_STORE_GW = 1   /* 有有效记录：ESP 凭据 + 记录网关 */
} net_prov_link_mode_t;

typedef struct
{
    net_prov_link_mode_t mode;
    uint8_t  use_esp_cred;      /* 恒为 1：STM32 不持路由器口令，在线/离线均走 ESP 自身凭据 */
    char     gateway_host[24];  /* 点分十进制；mode==STORE_GW 时有效 */
    uint16_t gateway_port;      /* mode==STORE_GW 时有效 */
} net_prov_link_t;

/* 4 字节 IPv4 → 点分十进制串；成功返回 1，参数非法/超长返回 0。 */
int net_prov_ipv4_to_host(const uint8_t ip[4], char *out, size_t cap);

/*
 * 依据 store 决策启动/恢复链接配置。
 * store 允许为 confirmed=0：此时 wifi_setup_store_load 返回 NOT_CONFIRMED（零总线访问），
 * 决策结果为 OFFLINE。参数非法（store/out 为 NULL）返回 -1；否则填 *out 并返回 0
 * （OFFLINE 也是成功决策，不视为错误）。
 */
int net_prov_policy_decide(wifi_setup_store_t *store, net_prov_link_t *out);

#endif /* NET_PROV_POLICY_H */
