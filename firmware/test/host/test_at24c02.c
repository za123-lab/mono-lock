/*
 * test_at24c02.c — AT24C02 纯 C 驱动核主机单元测试（gcc，假总线，无 HAL）。
 * 覆盖：0x50 探测（ACK/NACK/超时/未知错误归一）、读边界与错误传播、
 *       8 字节页拆分（跨页/非对齐/整片 256 B）、每页 tWR 延时、写中途失败、
 *       写后读回校验（一致/不一致/读错误）、空指针与容量越界。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "at24c02.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do \
    { \
        g_checks++; \
        if (!(cond)) \
        { \
            g_failures++; \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

typedef struct
{
    uint8_t mem[AT24C02_CAPACITY_BYTES];
    int probe_calls;
    int write_calls;
    int read_calls;
    int delay_calls;
    uint32_t delay_total_ms;
    uint32_t last_delay_ms;

    int probe_rc;
    int fail_write_on_call; /* 1 起计；0=不注入 */
    int fail_write_rc;
    int fail_read_on_call;  /* 1 起计；0=不注入 */
    int fail_read_rc;
    int corrupt_read;       /* 非 0：读回调把首字节取反 */

    uint8_t write_addr_log[40];
    uint16_t write_len_log[40];
} fake_bus_t;

static void fake_init(fake_bus_t *f)
{
    memset(f, 0, sizeof(*f));
    memset(f->mem, 0xFF, sizeof(f->mem));
    f->probe_rc = AT24C02_OK;
}

/* 模拟 24C02 页写缓冲：页内回绕覆盖页首（若驱动未按页拆分，会破坏页首数据）。 */
static int fake_write(void *ctx, uint8_t mem_addr, const uint8_t *data, uint16_t len)
{
    fake_bus_t *f = (fake_bus_t *)ctx;
    uint16_t i;
    uint16_t page_base;
    uint16_t offset;

    if (len == 0U)
    {
        f->probe_calls++;
        return f->probe_rc;
    }

    f->write_calls++;
    if (f->write_calls < 40)
    {
        f->write_addr_log[f->write_calls - 1] = mem_addr;
        f->write_len_log[f->write_calls - 1] = len;
    }
    if ((f->fail_write_on_call != 0) && (f->write_calls == f->fail_write_on_call))
    {
        return f->fail_write_rc;
    }
    if (data == NULL)
    {
        return AT24C02_ERR_ARG;
    }

    page_base = (uint16_t)(mem_addr & (uint16_t)~(AT24C02_PAGE_SIZE - 1U));
    offset = (uint16_t)(mem_addr % AT24C02_PAGE_SIZE);
    for (i = 0U; i < len; i++)
    {
        uint16_t within = (uint16_t)((offset + i) % AT24C02_PAGE_SIZE);
        f->mem[(uint16_t)(page_base + within)] = data[i];
    }
    return AT24C02_OK;
}

static int fake_read(void *ctx, uint8_t mem_addr, uint8_t *data, uint16_t len)
{
    fake_bus_t *f = (fake_bus_t *)ctx;
    uint16_t i;

    f->read_calls++;
    if ((f->fail_read_on_call != 0) && (f->read_calls == f->fail_read_on_call))
    {
        return f->fail_read_rc;
    }
    if (data == NULL)
    {
        return AT24C02_ERR_ARG;
    }
    for (i = 0U; i < len; i++)
    {
        /* 24C02 当前地址递增并回绕到 0（驱动已把长度限制在容量内）。 */
        data[i] = f->mem[(uint16_t)(((uint16_t)mem_addr + i) % AT24C02_CAPACITY_BYTES)];
    }
    if ((f->corrupt_read != 0) && (len > 0U))
    {
        data[0] = (uint8_t)(data[0] ^ 0xFFU);
    }
    return AT24C02_OK;
}

static void fake_delay(void *ctx, uint32_t ms)
{
    fake_bus_t *f = (fake_bus_t *)ctx;

    f->delay_calls++;
    f->delay_total_ms += ms;
    f->last_delay_ms = ms;
}

static at24c02_bus_t make_bus(fake_bus_t *f, int with_delay)
{
    at24c02_bus_t bus;

    bus.write = fake_write;
    bus.read = fake_read;
    bus.delay_ms = (with_delay != 0) ? fake_delay : NULL;
    (void)f;
    return bus;
}

static void test_constants(void)
{
    CHECK(AT24C02_CAPACITY_BYTES == 256U);
    CHECK(AT24C02_PAGE_SIZE == 8U);
    CHECK(AT24C02_ADDR_7BIT == 0x50U);
    CHECK(AT24C02_WRITE_CYCLE_MS == 5U);
}

static void test_probe(void)
{
    fake_bus_t f;
    at24c02_bus_t bus;

    fake_init(&f);
    bus = make_bus(&f, 1);
    CHECK(at24c02_probe(&bus, &f) == AT24C02_OK);
    CHECK(f.probe_calls == 1);
    CHECK(f.write_calls == 0);          /* 探测不写存储单元 */
    CHECK(f.read_calls == 0);
    CHECK(f.delay_calls == 0);

    fake_init(&f);
    f.probe_rc = AT24C02_ERR_NACK;
    CHECK(at24c02_probe(&bus, &f) == AT24C02_ERR_NACK);

    fake_init(&f);
    f.probe_rc = AT24C02_ERR_TIMEOUT;
    CHECK(at24c02_probe(&bus, &f) == AT24C02_ERR_TIMEOUT);

    fake_init(&f);
    f.probe_rc = -42; /* 未知 BSP 错误归一为总线错误 */
    CHECK(at24c02_probe(&bus, &f) == AT24C02_ERR_BUS);

    CHECK(at24c02_probe(NULL, &f) == AT24C02_ERR_ARG);
    bus.write = NULL;
    CHECK(at24c02_probe(&bus, &f) == AT24C02_ERR_ARG);
}

static void test_read(void)
{
    fake_bus_t f;
    at24c02_bus_t bus;
    uint8_t buf[32];
    uint16_t i;

    fake_init(&f);
    for (i = 0U; i < AT24C02_CAPACITY_BYTES; i++)
    {
        f.mem[i] = (uint8_t)(i ^ 0x5AU);
    }
    bus = make_bus(&f, 1);

    memset(buf, 0, sizeof(buf));
    CHECK(at24c02_read(&bus, &f, 0x10U, buf, 8U) == AT24C02_OK);
    CHECK(f.read_calls == 1);
    for (i = 0U; i < 8U; i++)
    {
        CHECK(buf[i] == (uint8_t)((0x10U + i) ^ 0x5AU));
    }

    /* len==0：立即成功，不做总线访问。 */
    CHECK(at24c02_read(&bus, &f, 0x10U, buf, 0U) == AT24C02_OK);
    CHECK(f.read_calls == 1);

    /* NULL data（len>0）、越界、非法参数：不发起总线访问。 */
    CHECK(at24c02_read(&bus, &f, 0x10U, NULL, 4U) == AT24C02_ERR_ARG);
    CHECK(at24c02_read(&bus, &f, 250U, buf, 10U) == AT24C02_ERR_ARG);
    CHECK(at24c02_read(&bus, &f, 255U, buf, 2U) == AT24C02_ERR_ARG);
    CHECK(f.read_calls == 1);
    CHECK(at24c02_read(NULL, &f, 0U, buf, 1U) == AT24C02_ERR_ARG);

    /* 末字节可读；读回长度 1。 */
    memset(buf, 0, sizeof(buf));
    CHECK(at24c02_read(&bus, &f, 255U, buf, 1U) == AT24C02_OK);
    CHECK(buf[0] == (uint8_t)(0xFFU ^ 0x5AU));

    /* 错误码传播与未知负值归一。 */
    fake_init(&f);
    f.fail_read_on_call = 1;
    f.fail_read_rc = AT24C02_ERR_NACK;
    CHECK(at24c02_read(&bus, &f, 0U, buf, 1U) == AT24C02_ERR_NACK);

    fake_init(&f);
    f.fail_read_on_call = 1;
    f.fail_read_rc = AT24C02_ERR_TIMEOUT;
    CHECK(at24c02_read(&bus, &f, 0U, buf, 1U) == AT24C02_ERR_TIMEOUT);

    fake_init(&f);
    f.fail_read_on_call = 1;
    f.fail_read_rc = -99;
    CHECK(at24c02_read(&bus, &f, 0U, buf, 1U) == AT24C02_ERR_BUS);

    bus.read = NULL;
    CHECK(at24c02_read(&bus, &f, 0U, buf, 1U) == AT24C02_ERR_ARG);
}

static void test_write_basic_and_page_split(void)
{
    fake_bus_t f;
    at24c02_bus_t bus;
    const uint8_t data[20] =
    {
        0x10U, 0x11U, 0x12U, 0x13U, 0x14U, 0x15U, 0x16U, 0x17U,
        0x18U, 0x19U, 0x1AU, 0x1BU, 0x1CU, 0x1DU, 0x1EU, 0x1FU,
        0x20U, 0x21U, 0x22U, 0x23U
    };
    const uint8_t single[8] = { 0xA0U, 0xA1U, 0xA2U, 0xA3U, 0xA4U, 0xA5U, 0xA6U, 0xA7U };
    const uint8_t cross[6] = { 0xB0U, 0xB1U, 0xB2U, 0xB3U, 0xB4U, 0xB5U };
    uint8_t full[AT24C02_CAPACITY_BYTES];
    uint16_t i;

    fake_init(&f);
    bus = make_bus(&f, 1);

    /* 单页写：1 次总线写 + 1 次 5 ms 延时。 */
    CHECK(at24c02_write(&bus, &f, 0x00U, single, 8U) == AT24C02_OK);
    CHECK(f.write_calls == 1);
    CHECK(f.write_addr_log[0] == 0x00U);
    CHECK(f.write_len_log[0] == 8U);
    CHECK(f.delay_calls == 1);
    CHECK(f.last_delay_ms == AT24C02_WRITE_CYCLE_MS);
    CHECK(memcmp(f.mem, single, 8U) == 0);

    /* 跨物理页：addr=6 len=6 -> 先 6..7(2 B)，再 8..11(4 B)；不得回绕覆盖 0..3。 */
    fake_init(&f);
    CHECK(at24c02_write(&bus, &f, 6U, cross, 6U) == AT24C02_OK);
    CHECK(f.write_calls == 2);
    CHECK(f.write_addr_log[0] == 6U);
    CHECK(f.write_len_log[0] == 2U);
    CHECK(f.write_addr_log[1] == 8U);
    CHECK(f.write_len_log[1] == 4U);
    CHECK(f.delay_calls == 2);
    CHECK(f.delay_total_ms == (2U * AT24C02_WRITE_CYCLE_MS));
    CHECK(memcmp(&f.mem[6], cross, 6U) == 0);
    CHECK(f.mem[0] == 0xFFU); /* 页首没有被回绕覆盖 */

    /* 非对齐跨多页：addr=3 len=20 -> 5 B(3..7) + 8 B(8..15) + 7 B(16..22)。 */
    fake_init(&f);
    CHECK(at24c02_write(&bus, &f, 3U, data, 20U) == AT24C02_OK);
    CHECK(f.write_calls == 3);
    CHECK(f.write_addr_log[0] == 3U);
    CHECK(f.write_len_log[0] == 5U);
    CHECK(f.write_addr_log[1] == 8U);
    CHECK(f.write_len_log[1] == 8U);
    CHECK(f.write_addr_log[2] == 16U);
    CHECK(f.write_len_log[2] == 7U);
    CHECK(f.delay_calls == 3);
    CHECK(f.delay_total_ms == (3U * AT24C02_WRITE_CYCLE_MS));
    CHECK(memcmp(&f.mem[3], data, 20U) == 0);
    CHECK(f.mem[2] == 0xFFU);
    CHECK(f.mem[23] == 0xFFU);

    /* 整片 256 B：32 页 × 每页 8 B，32 次延时。 */
    fake_init(&f);
    for (i = 0U; i < AT24C02_CAPACITY_BYTES; i++)
    {
        full[i] = (uint8_t)(255U - i);
    }
    CHECK(at24c02_write(&bus, &f, 0U, full, AT24C02_CAPACITY_BYTES) == AT24C02_OK);
    CHECK(f.write_calls == 32);
    CHECK(f.delay_calls == 32);
    CHECK(f.delay_total_ms == (32U * AT24C02_WRITE_CYCLE_MS));
    CHECK(memcmp(f.mem, full, AT24C02_CAPACITY_BYTES) == 0);
    for (i = 0U; i < 32U; i++)
    {
        CHECK(f.write_len_log[i] == 8U);
        CHECK(f.write_addr_log[i] == (uint8_t)(i * 8U));
    }
}

static void test_write_errors(void)
{
    fake_bus_t f;
    at24c02_bus_t bus;
    uint8_t data[20] =
    {
        0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x07U, 0x08U,
        0x09U, 0x0AU, 0x0BU, 0x0CU, 0x0DU, 0x0EU, 0x0FU, 0x10U,
        0x11U, 0x12U, 0x13U, 0x14U
    };

    fake_init(&f);
    bus = make_bus(&f, 1);

    /* 参数与边界：不发起任何总线访问与延时。 */
    CHECK(at24c02_write(&bus, &f, 0U, data, 0U) == AT24C02_OK);
    CHECK(at24c02_write(&bus, &f, 0U, NULL, 4U) == AT24C02_ERR_ARG);
    CHECK(at24c02_write(&bus, &f, 250U, data, 10U) == AT24C02_ERR_ARG);
    CHECK(at24c02_write(NULL, &f, 0U, data, 1U) == AT24C02_ERR_ARG);
    CHECK(f.write_calls == 0);
    CHECK(f.delay_calls == 0);

    /* 缺少 delay_ms：写路径直接拒绝，不发起总线访问。 */
    bus = make_bus(&f, 0);
    CHECK(at24c02_write(&bus, &f, 0U, data, 8U) == AT24C02_ERR_ARG);
    CHECK(f.write_calls == 0);
    CHECK(f.delay_calls == 0);
    bus = make_bus(&f, 1);

    /* 第 2 页失败：返回该错误，只等待第 1 页的 tWR，不继续第 3 页。 */
    fake_init(&f);
    f.fail_write_on_call = 2;
    f.fail_write_rc = AT24C02_ERR_TIMEOUT;
    CHECK(at24c02_write(&bus, &f, 3U, data, 20U) == AT24C02_ERR_TIMEOUT);
    CHECK(f.write_calls == 2);
    CHECK(f.delay_calls == 1);
    CHECK(memcmp(&f.mem[3], data, 5U) == 0); /* 第 1 页已提交（逐页提交，无回滚） */

    /* 未知负错误值归一为 BUS。 */
    fake_init(&f);
    f.fail_write_on_call = 1;
    f.fail_write_rc = -77;
    CHECK(at24c02_write(&bus, &f, 0U, data, 16U) == AT24C02_ERR_BUS);
    CHECK(f.write_calls == 1);

    /* NACK 原样返回。 */
    fake_init(&f);
    f.fail_write_on_call = 1;
    f.fail_write_rc = AT24C02_ERR_NACK;
    CHECK(at24c02_write(&bus, &f, 0U, data, 8U) == AT24C02_ERR_NACK);
    CHECK(f.delay_calls == 0);

    /* write_verify 空指针/越界检查。 */
    CHECK(at24c02_write_verify(&bus, &f, 0U, data, 0U) == AT24C02_OK);
    CHECK(at24c02_write_verify(&bus, &f, 0U, NULL, 4U) == AT24C02_ERR_ARG);
    CHECK(at24c02_write_verify(&bus, &f, 250U, data, 10U) == AT24C02_ERR_ARG);
    CHECK(at24c02_write_verify(NULL, &f, 0U, data, 4U) == AT24C02_ERR_ARG);
}

static void test_write_verify(void)
{
    fake_bus_t f;
    at24c02_bus_t bus;
    const uint8_t data[12] =
    {
        0x30U, 0x31U, 0x32U, 0x33U, 0x34U, 0x35U,
        0x36U, 0x37U, 0x38U, 0x39U, 0x3AU, 0x3BU
    };

    fake_init(&f);
    bus = make_bus(&f, 1);

    /* 写入 + 读回一致。 */
    CHECK(at24c02_write_verify(&bus, &f, 0x20U, data, 12U) == AT24C02_OK);
    CHECK(memcmp(&f.mem[0x20], data, 12U) == 0);
    CHECK(f.write_calls == 2); /* 0x20..0x27 一页、0x28..0x2B 一页 */
    CHECK(f.read_calls >= 1);
    CHECK(f.delay_calls == 2);

    /* 读回不一致 -> ERR_VERIFY。 */
    fake_init(&f);
    f.corrupt_read = 1;
    CHECK(at24c02_write_verify(&bus, &f, 0x20U, data, 12U) == AT24C02_ERR_VERIFY);

    /* 读回错误码传播。 */
    fake_init(&f);
    f.fail_read_on_call = 1;
    f.fail_read_rc = AT24C02_ERR_TIMEOUT;
    CHECK(at24c02_write_verify(&bus, &f, 0x20U, data, 4U) == AT24C02_ERR_TIMEOUT);
    CHECK(f.write_calls == 1);

    /* 写错误传播且不再读。 */
    fake_init(&f);
    f.fail_write_on_call = 1;
    f.fail_write_rc = AT24C02_ERR_NACK;
    CHECK(at24c02_write_verify(&bus, &f, 0x20U, data, 4U) == AT24C02_ERR_NACK);
    CHECK(f.read_calls == 0);

    /* 超过 32 B 读回窗口的分段校验。 */
    fake_init(&f);
    {
        uint8_t big[64];
        uint16_t i;
        for (i = 0U; i < 64U; i++)
        {
            big[i] = (uint8_t)(i + 1U);
        }
        CHECK(at24c02_write_verify(&bus, &f, 0x40U, big, 64U) == AT24C02_OK);
        CHECK(f.read_calls == 2); /* 64 B 按 32 B 分两段读回 */
        /* 末段不一致同样报 ERR_VERIFY。 */
        fake_init(&f);
        f.corrupt_read = 1;
        CHECK(at24c02_write_verify(&bus, &f, 0x40U, big, 64U) == AT24C02_ERR_VERIFY);
    }
}

int main(void)
{
    test_constants();
    test_probe();
    test_read();
    test_write_basic_and_page_split();
    test_write_errors();
    test_write_verify();

    printf("test_at24c02: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
