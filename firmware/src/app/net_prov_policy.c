/*
 * net_prov_policy.c —— 网络配置来源纯决策实现。说明见 net_prov_policy.h。
 *
 * 默认构建（未定义 LOCK_INTEG）为空翻译单元，避免默认目标引入存储/网络符号（零回归）；
 * 主机测试用 -DNET_PROV_POLICY_HOST_TEST 编入实现。
 */
#if defined(LOCK_INTEG) || defined(NET_PROV_POLICY_HOST_TEST)

#include <string.h>
#include "net_prov_policy.h"

int net_prov_ipv4_to_host(const uint8_t ip[4], char *out, size_t cap)
{
    char tmp[16];
    size_t p = 0u;
    uint8_t i;

    if ((ip == NULL) || (out == NULL) || (cap < 8u))
    {
        return 0;
    }
    for (i = 0u; i < 4u; i++)
    {
        uint8_t v = ip[i];
        char rev[3];
        size_t r = 0u;

        if (v == 0u)
        {
            rev[r++] = '0';
        }
        else
        {
            while (v > 0u)
            {
                rev[r++] = (char)('0' + (v % 10u));
                v = (uint8_t)(v / 10u);
            }
        }
        if ((p + r + ((i < 3u) ? 1u : 0u) + 1u) > sizeof(tmp))
        {
            return 0;
        }
        while (r > 0u) { tmp[p++] = rev[--r]; }
        if (i < 3u) { tmp[p++] = '.'; }
    }
    tmp[p] = '\0';
    if ((p + 1u) > cap)
    {
        return 0;
    }
    memcpy(out, tmp, p + 1u);
    return 1;
}

int net_prov_policy_decide(wifi_setup_store_t *store, net_prov_link_t *out)
{
    wifi_setup_cfg_rec_t rec;

    if ((store == NULL) || (out == NULL))
    {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->mode = NET_PROV_LINK_OFFLINE;
    out->use_esp_cred = 1u;   /* 离线/在线都走 ESP 自身凭据：STM32 不持路由器明文口令 */
    out->gateway_port = 0u;

    /* confirmed=0 时 load 直接返回 ERR_NOT_CONFIRMED 且零总线访问，这里自然落到 OFFLINE。 */
    if (wifi_setup_store_load(store, &rec) == WIFI_SETUP_STORE_OK)
    {
        if ((rec.network_configured != 0u) && (rec.port != 0u) &&
            (net_prov_ipv4_to_host(rec.ipv4, out->gateway_host, sizeof(out->gateway_host)) != 0))
        {
            out->mode = NET_PROV_LINK_STORE_GW;
            out->gateway_port = rec.port;
        }
    }
    return 0;
}

#endif /* LOCK_INTEG || NET_PROV_POLICY_HOST_TEST */
