/*
 * net_prov_policy 主机单元测试（v0.5.0 / P1 路线 A：网络配置来源纯决策）。
 *
 * 覆盖启动/恢复决策的全路径（对应 docs/41 §5.1/§5.2、§9 主机单测）：
 *   - 分区未确认(confirmed=0) → OFFLINE 且零总线访问（fail-closed）；
 *   - 已确认但空记录 → OFFLINE（首次配网前离线等配网）；
 *   - 已确认且有有效记录 → STORE_GW + 记录网关 + use_esp_cred=1（有记录在线）；
 *   - 记录 network_configured=0 → OFFLINE（网关未配置）；
 *   - 断电重启模拟（同一假 EEPROM 重建 store 再决策）→ 仍读回记录网关；
 *   - 取消/超时恢复语义：记录仍在即 STORE_GW，记录缺失即 OFFLINE；
 *   - IPv4 格式化边界与参数空指针。
 * 另验证 net_prov_ipv4_to_host 的“逐字段”正确性（不是简单子串）。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "wifi_setup_store.h"
#include "net_prov_policy.h"

static unsigned g_checks = 0u;
static unsigned g_failed = 0u;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

typedef struct
{
    uint8_t mem[256];
    int     rd_count;
    int     wr_count;
} faket_t;

static int fbus_write(void *ctx, uint8_t mem_addr, const uint8_t *data, uint16_t len)
{
    faket_t *f = (faket_t *)ctx;
    f->wr_count++;
    if ((uint16_t)mem_addr + len > 256u) { return AT24C02_ERR_ARG; }
    if (len > 0u) { memcpy(&f->mem[mem_addr], data, len); }
    return 0;
}

static int fbus_read(void *ctx, uint8_t mem_addr, uint8_t *data, uint16_t len)
{
    faket_t *f = (faket_t *)ctx;
    f->rd_count++;
    if ((uint16_t)mem_addr + len > 256u) { return AT24C02_ERR_ARG; }
    memcpy(data, &f->mem[mem_addr], len);
    return 0;
}

static void fbus_delay(void *ctx, uint32_t ms)
{
    (void)ctx;
    (void)ms;
}

static void make(faket_t *f, wifi_setup_store_t *st, at24c02_bus_t *bus, uint8_t confirmed)
{
    memset(f, 0, sizeof(*f));
    memset(bus, 0, sizeof(*bus));
    bus->write = fbus_write;
    bus->read = fbus_read;
    bus->delay_ms = fbus_delay;
    CHECK(wifi_setup_store_init(st, bus, f, confirmed) == WIFI_SETUP_STORE_OK);
}

/* confirmed=0：fail-closed，零总线访问，决策 OFFLINE。 */
static void test_offline_unconfirmed(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    net_prov_link_t link;

    make(&f, &st, &bus, 0u);
    CHECK(net_prov_policy_decide(&st, &link) == 0);
    CHECK(link.mode == NET_PROV_LINK_OFFLINE);
    CHECK(link.use_esp_cred == 1u);
    CHECK(link.gateway_host[0] == '\0');
    CHECK(link.gateway_port == 0u);
    CHECK(f.rd_count == 0 && f.wr_count == 0);   /* 未确认：零总线访问 */
}

/* 已确认但空记录：OFFLINE。 */
static void test_offline_empty(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    net_prov_link_t link;

    make(&f, &st, &bus, 1u);
    CHECK(net_prov_policy_decide(&st, &link) == 0);
    CHECK(link.mode == NET_PROV_LINK_OFFLINE);
    CHECK(link.use_esp_cred == 1u);
    CHECK(link.gateway_port == 0u);
}

/* 已确认 + 有效记录：STORE_GW + 记录网关 + ESP 凭据。 */
static void test_store_gateway(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    net_prov_link_t link;
    uint8_t ip[4] = {192, 168, 1, 100};

    make(&f, &st, &bus, 1u);
    CHECK(wifi_setup_store_save(&st, ip, 4001u, 1u, NULL) == WIFI_SETUP_STORE_OK);
    CHECK(net_prov_policy_decide(&st, &link) == 0);
    CHECK(link.mode == NET_PROV_LINK_STORE_GW);
    CHECK(link.use_esp_cred == 1u);
    CHECK(strcmp(link.gateway_host, "192.168.1.100") == 0);
    CHECK(link.gateway_port == 4001u);
}

/* 记录 network_configured=0：即使有记录也 OFFLINE（网关未配置）。 */
static void test_store_unconfigured(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    net_prov_link_t link;
    uint8_t ip[4] = {10, 0, 0, 2};

    make(&f, &st, &bus, 1u);
    CHECK(wifi_setup_store_save(&st, ip, 4002u, 0u, NULL) == WIFI_SETUP_STORE_OK);
    CHECK(net_prov_policy_decide(&st, &link) == 0);
    CHECK(link.mode == NET_PROV_LINK_OFFLINE);
    CHECK(link.gateway_port == 0u);
}

/* 断电重启模拟：同一假 EEPROM 重建 store（confirmed=1），仍读回记录网关。 */
static void test_reboot_reads_store(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    net_prov_link_t link;
    uint8_t ip[4] = {172, 16, 5, 9};

    make(&f, &st, &bus, 1u);
    CHECK(wifi_setup_store_save(&st, ip, 4100u, 1u, NULL) == WIFI_SETUP_STORE_OK);
    /* 模拟断电：仅保留 EEPROM 内容，重建 store 与总线对象 */
    memset(&bus, 0, sizeof(bus));
    bus.write = fbus_write;
    bus.read = fbus_read;
    bus.delay_ms = fbus_delay;
    CHECK(wifi_setup_store_init(&st, &bus, &f, 1u) == WIFI_SETUP_STORE_OK);
    CHECK(net_prov_policy_decide(&st, &link) == 0);
    CHECK(link.mode == NET_PROV_LINK_STORE_GW);
    CHECK(strcmp(link.gateway_host, "172.16.5.9") == 0);
    CHECK(link.gateway_port == 4100u);
}

/* IPv4 逐字段格式化（含 0/255 边界与超小缓冲）。 */
static void test_ipv4_format(void)
{
    char out[24];
    uint8_t ip1[4] = {0, 0, 0, 0};
    uint8_t ip2[4] = {255, 254, 253, 1};
    uint8_t ip3[4] = {10, 20, 30, 40};

    CHECK(net_prov_ipv4_to_host(ip1, out, sizeof(out)) == 1 && strcmp(out, "0.0.0.0") == 0);
    CHECK(net_prov_ipv4_to_host(ip2, out, sizeof(out)) == 1 && strcmp(out, "255.254.253.1") == 0);
    CHECK(net_prov_ipv4_to_host(ip3, out, sizeof(out)) == 1 && strcmp(out, "10.20.30.40") == 0);
    CHECK(net_prov_ipv4_to_host(ip3, out, 7u) == 0);      /* 缓冲不足 */
    CHECK(net_prov_ipv4_to_host(NULL, out, sizeof(out)) == 0);
    CHECK(net_prov_ipv4_to_host(ip3, NULL, sizeof(out)) == 0);
}

/* 参数空指针：decide 返回 -1。 */
static void test_null_args(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    net_prov_link_t link;

    make(&f, &st, &bus, 1u);
    CHECK(net_prov_policy_decide(NULL, &link) == -1);
    CHECK(net_prov_policy_decide(&st, NULL) == -1);
}

int main(void)
{
    test_offline_unconfirmed();
    test_offline_empty();
    test_store_gateway();
    test_store_unconfigured();
    test_reboot_reads_store();
    test_ipv4_format();
    test_null_args();

    if (g_failed != 0u)
    {
        fprintf(stderr, "net_prov_policy: %u checks, %u FAILED\n", g_checks, g_failed);
        return 1;
    }
    printf("net_prov_policy: %u checks passed.\n", g_checks);
    return 0;
}
