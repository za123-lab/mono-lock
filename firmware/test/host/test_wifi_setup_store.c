/*
 * wifi_setup_store 主机单元测试（v0.5.0 / P1 新增：AT24C02 A/B 网关配置存储）。
 * 覆盖：confirmed=0 零总线访问；A/B 保存与重载、seq 递增与选择、seq 回绕、
 *       CRC/版本/端口非法记录、写失败/读回失败时旧槽保留。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "wifi_setup_store.h"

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
    int     fail_writes;    /* 1=所有写失败 */
    int     fail_reads;     /* 1=所有读失败 */
    int     corrupt_32;     /* 1=32 字节整记录写后翻转首字节（模拟读回不一致） */
} faket_t;

static int fbus_write(void *ctx, uint8_t mem_addr, const uint8_t *data, uint16_t len)
{
    faket_t *f = (faket_t *)ctx;
    f->wr_count++;
    if (f->fail_writes) { return AT24C02_ERR_NACK; }
    if ((uint16_t)mem_addr + len > 256u) { return AT24C02_ERR_ARG; }
    if (len > 0u)
    {
        memcpy(&f->mem[mem_addr], data, len);
        /* at24c02_write 按 8 字节页拆分，故以“起始地址恰为槽首字节”识别整记录写的首页 */
        if (f->corrupt_32 &&
            ((mem_addr == WIFI_SETUP_SLOT_A_ADDR) || (mem_addr == WIFI_SETUP_SLOT_B_ADDR)))
        {
            f->mem[mem_addr] ^= 0xFFu;   /* 破坏魔数，触发读回校验失败 */
        }
    }
    return 0;
}

static int fbus_read(void *ctx, uint8_t mem_addr, uint8_t *data, uint16_t len)
{
    faket_t *f = (faket_t *)ctx;
    f->rd_count++;
    if (f->fail_reads) { return AT24C02_ERR_NACK; }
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

/* 直接用记录布局 + 公开 crc 构造一条原始记录写入假 EEPROM（绕过 save，用于构造非法/回绕记录）。 */
static void craft(faket_t *f, uint8_t addr, uint8_t version, uint32_t seq,
                  const uint8_t ipv4[4], uint16_t port, uint8_t flags)
{
    uint8_t *p = &f->mem[addr];
    uint16_t crc;
    memset(p, 0, WIFI_SETUP_SLOT_SIZE);
    p[0] = WIFI_SETUP_REC_MAGIC0;
    p[1] = WIFI_SETUP_REC_MAGIC1;
    p[2] = version;
    p[3] = flags;
    p[4] = (uint8_t)(seq & 0xFFu);
    p[5] = (uint8_t)((seq >> 8) & 0xFFu);
    p[6] = (uint8_t)((seq >> 16) & 0xFFu);
    p[7] = (uint8_t)((seq >> 24) & 0xFFu);
    p[8] = ipv4[0]; p[9] = ipv4[1]; p[10] = ipv4[2]; p[11] = ipv4[3];
    p[12] = (uint8_t)(port & 0xFFu);
    p[13] = (uint8_t)((port >> 8) & 0xFFu);
    p[14] = (uint8_t)((flags & WIFI_SETUP_REC_FLAG_NETCFG) ? 1u : 0u);
    crc = wifi_setup_store_crc16(p + 4u, WIFI_SETUP_SLOT_SIZE - 4u - 2u);
    p[WIFI_SETUP_SLOT_SIZE - 2u] = (uint8_t)(crc & 0xFFu);
    p[WIFI_SETUP_SLOT_SIZE - 1u] = (uint8_t)((crc >> 8) & 0xFFu);
}

static void test_confirmed_zero_no_bus(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    wifi_setup_cfg_rec_t rec;
    uint8_t ip[4] = {192, 168, 1, 10};

    make(&f, &st, &bus, 0);
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_ERR_NOT_CONFIRMED);
    CHECK(wifi_setup_store_save(&st, ip, 4001u, 1u, NULL) == WIFI_SETUP_STORE_ERR_NOT_CONFIRMED);
    CHECK(f.rd_count == 0 && f.wr_count == 0);

    /* 运行期开启后再访问 */
    wifi_setup_store_set_confirmed(&st, 1);
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);
    CHECK(f.rd_count > 0);
}

static void test_save_load_roundtrip(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    wifi_setup_cfg_rec_t rec;
    uint8_t ip[4] = {192, 168, 1, 10};
    uint32_t seq = 0u;

    make(&f, &st, &bus, 1);
    CHECK(wifi_setup_store_save(&st, ip, 4001u, 1u, &seq) == WIFI_SETUP_STORE_OK);
    CHECK(seq == 1u);
    memset(&rec, 0, sizeof(rec));
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_OK);
    CHECK(rec.seq == 1u);
    CHECK(rec.ipv4[0] == 192 && rec.ipv4[1] == 168 && rec.ipv4[2] == 1 && rec.ipv4[3] == 10);
    CHECK(rec.port == 4001u);
    CHECK(rec.network_configured == 1u);
}

static void test_two_saves_alternate_and_newest(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    wifi_setup_cfg_rec_t rec;
    uint8_t ip1[4] = {192, 168, 1, 10};
    uint8_t ip2[4] = {10, 0, 0, 5};
    uint32_t seq = 0u;

    make(&f, &st, &bus, 1);
    CHECK(wifi_setup_store_save(&st, ip1, 4001u, 1u, &seq) == WIFI_SETUP_STORE_OK);
    CHECK(seq == 1u);
    CHECK((f.mem[WIFI_SETUP_SLOT_A_ADDR + 3] & WIFI_SETUP_REC_FLAG_VALID) != 0u); /* 首写 A */
    CHECK(wifi_setup_store_save(&st, ip2, 5000u, 1u, &seq) == WIFI_SETUP_STORE_OK);
    CHECK(seq == 2u);
    CHECK((f.mem[WIFI_SETUP_SLOT_B_ADDR + 3] & WIFI_SETUP_REC_FLAG_VALID) != 0u); /* 次写 B */
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_OK);
    CHECK(rec.seq == 2u && rec.port == 5000u && rec.ipv4[0] == 10);
}

static void test_seq_wrap_selection(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    wifi_setup_cfg_rec_t rec;
    uint8_t ipa[4] = {1, 1, 1, 1};
    uint8_t ipb[4] = {2, 2, 2, 2};

    make(&f, &st, &bus, 1);
    /* A: seq=0xFFFFFFFF（旧），B: seq=0（0xFFFFFFFF+1 回绕后为新） */
    craft(&f, WIFI_SETUP_SLOT_A_ADDR, WIFI_SETUP_REC_VERSION, 0xFFFFFFFFu, ipa, 4001u,
          WIFI_SETUP_REC_FLAG_VALID | WIFI_SETUP_REC_FLAG_NETCFG);
    craft(&f, WIFI_SETUP_SLOT_B_ADDR, WIFI_SETUP_REC_VERSION, 0u, ipb, 4002u,
          WIFI_SETUP_REC_FLAG_VALID | WIFI_SETUP_REC_FLAG_NETCFG);
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_OK);
    CHECK(rec.seq == 0u && rec.port == 4002u && rec.ipv4[0] == 2);
}

static void test_invalid_records(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    wifi_setup_cfg_rec_t rec;
    uint8_t ip[4] = {192, 168, 1, 10};

    /* 版本错误 -> 无效 */
    make(&f, &st, &bus, 1);
    craft(&f, WIFI_SETUP_SLOT_A_ADDR, 2u, 1u, ip, 4001u, WIFI_SETUP_REC_FLAG_VALID);
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);

    /* CRC 破坏 -> 无效 */
    make(&f, &st, &bus, 1);
    craft(&f, WIFI_SETUP_SLOT_A_ADDR, WIFI_SETUP_REC_VERSION, 1u, ip, 4001u, WIFI_SETUP_REC_FLAG_VALID);
    f.mem[WIFI_SETUP_SLOT_A_ADDR + 8] ^= 0x01u;   /* 改动正文，CRC 不再匹配 */
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);

    /* 端口 0 -> 无效（即使 CRC 正确） */
    make(&f, &st, &bus, 1);
    craft(&f, WIFI_SETUP_SLOT_A_ADDR, WIFI_SETUP_REC_VERSION, 1u, ip, 0u, WIFI_SETUP_REC_FLAG_VALID);
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);

    /* 未置 VALID 位 -> 无效 */
    make(&f, &st, &bus, 1);
    craft(&f, WIFI_SETUP_SLOT_A_ADDR, WIFI_SETUP_REC_VERSION, 1u, ip, 4001u, 0u);
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_ERR_EMPTY);

    /* 一槽坏一槽好 -> 选好的 */
    make(&f, &st, &bus, 1);
    craft(&f, WIFI_SETUP_SLOT_A_ADDR, 2u, 5u, ip, 4001u, WIFI_SETUP_REC_FLAG_VALID);   /* 坏版本 */
    craft(&f, WIFI_SETUP_SLOT_B_ADDR, WIFI_SETUP_REC_VERSION, 3u, ip, 4002u,
          WIFI_SETUP_REC_FLAG_VALID | WIFI_SETUP_REC_FLAG_NETCFG);
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_OK);
    CHECK(rec.seq == 3u && rec.port == 4002u);
}

static void test_write_failure_preserves_old(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    wifi_setup_cfg_rec_t rec;
    uint8_t ip1[4] = {192, 168, 1, 10};
    uint8_t ip2[4] = {10, 0, 0, 9};

    make(&f, &st, &bus, 1);
    CHECK(wifi_setup_store_save(&st, ip1, 4001u, 1u, NULL) == WIFI_SETUP_STORE_OK);
    f.fail_writes = 1;   /* 之后所有写失败 */
    CHECK(wifi_setup_store_save(&st, ip2, 5000u, 1u, NULL) == WIFI_SETUP_STORE_ERR_IO);
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_OK);
    CHECK(rec.seq == 1u && rec.port == 4001u && rec.ipv4[0] == 192);  /* 旧槽保留 */
}

static void test_readback_verify_failure_preserves_old(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    wifi_setup_cfg_rec_t rec;
    uint8_t ip1[4] = {192, 168, 1, 10};
    uint8_t ip2[4] = {10, 0, 0, 9};

    make(&f, &st, &bus, 1);
    CHECK(wifi_setup_store_save(&st, ip1, 4001u, 1u, NULL) == WIFI_SETUP_STORE_OK);
    f.corrupt_32 = 1;    /* 整记录写后翻转首字节 -> 读回校验失败 */
    CHECK(wifi_setup_store_save(&st, ip2, 5000u, 1u, NULL) == WIFI_SETUP_STORE_ERR_VERIFY);
    f.corrupt_32 = 0;
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_OK);
    CHECK(rec.seq == 1u && rec.port == 4001u);  /* 旧 A 槽完好 */
}

static void test_read_failure(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    wifi_setup_cfg_rec_t rec;

    make(&f, &st, &bus, 1);
    f.fail_reads = 1;
    CHECK(wifi_setup_store_load(&st, &rec) == WIFI_SETUP_STORE_ERR_IO);
}

static void test_arg_validation(void)
{
    faket_t f;
    at24c02_bus_t bus;
    wifi_setup_store_t st;
    uint8_t ip[4] = {1, 2, 3, 4};

    make(&f, &st, &bus, 1);
    CHECK(wifi_setup_store_save(&st, NULL, 4001u, 1u, NULL) == WIFI_SETUP_STORE_ERR_ARG);
    CHECK(wifi_setup_store_save(&st, ip, 0u, 1u, NULL) == WIFI_SETUP_STORE_ERR_ARG);
}

int main(void)
{
    test_confirmed_zero_no_bus();
    test_save_load_roundtrip();
    test_two_saves_alternate_and_newest();
    test_seq_wrap_selection();
    test_invalid_records();
    test_write_failure_preserves_old();
    test_readback_verify_failure_preserves_old();
    test_read_failure();
    test_arg_validation();

    if (g_failed != 0u)
    {
        fprintf(stderr, "wifi_setup_store: %u/%u checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("wifi_setup_store: %u checks passed\n", g_checks);
    return 0;
}