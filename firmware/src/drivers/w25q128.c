/*
 * W25Q128JV 纯 C 驱动核（无 HAL、无全局状态，可在主机用假总线测试）。
 *
 * 依据：W25Q128JV 数据手册（命令 0x9F/0x03/0x02/0x20/0x06/0x05，256 B 页，4 KiB 扇区）；
 *       docs/03-引脚分配表.md（SPI1 PB3/PB4/PB5、F_CS PB14；与 NRF24L01/RC522 共用 SPI1）；
 *       docs/11 §3（每次事务只选一个从设备；Flash 内部忙时不得占着总线轮询）。
 *
 * 默认只读识别：目标自检只调用 w25q128_read_jedec()，不调用本文件的擦/写接口。
 * 擦/写接口在主机用假总线验证时序与错误路径，目标上是否启用由更高层任务决定。
 */
#include "w25q128.h"

#include <string.h>

/* 读数据时发送的 0xFF 哑元；分块发送以限制单次 SPI 事务长度与栈占用。 */
static const uint8_t s_dummy_ff[64] =
{
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu
};

/* millis 卡死（始终返回同一值）时的硬轮询上限，防止无界循环。 */
#define W25Q128_POLL_HARD_LIMIT 1000000UL

static int w25q128_bus_ok(const w25q128_bus_t *bus)
{
    return (bus != NULL) && (bus->cs != NULL) && (bus->transfer != NULL);
}

/* BSP 返回已知负错误码（-1..-9）时原样传播；其余归一为总线错误。 */
static int w25q128_map_ret(int ret)
{
    if (ret == 0)
    {
        return W25Q128_OK;
    }
    if ((ret <= W25Q128_ERR_ARG) && (ret >= W25Q128_ERR_VERIFY))
    {
        return ret;
    }
    return W25Q128_ERR_BUS;
}

static int w25q128_xfer(const w25q128_bus_t *bus, void *ctx,
                        const uint8_t *tx, uint8_t *rx, uint16_t len)
{
    /* tx/rx 都由驱动提供非 NULL 缓冲，BSP 只需全双工传输 len 字节。 */
    return w25q128_map_ret(bus->transfer(ctx, tx, rx, len));
}

/* 仅命令（1 字节）事务；CS 在函数内拉低/释放。 */
static int w25q128_cmd_only(const w25q128_bus_t *bus, void *ctx, uint8_t cmd)
{
    uint8_t tx = cmd;
    uint8_t rx = 0u;
    int ret;

    bus->cs(ctx, 1);
    ret = w25q128_xfer(bus, ctx, &tx, &rx, 1u);
    bus->cs(ctx, 0);
    return ret;
}

/* 写使能 0x06。调用方随后必须在同一次 Flash 事务内发写/擦命令。 */
static int w25q128_write_enable(const w25q128_bus_t *bus, void *ctx)
{
    return w25q128_cmd_only(bus, ctx, W25Q128_CMD_WRITE_ENABLE);
}

/* 无 millis 时的轮询次数预算：ceil((timeout_ms+1)*1000/POLL_US)，至少 1 次。 */
static uint32_t w25q128_poll_budget(uint32_t timeout_ms)
{
    uint64_t polls = ((uint64_t)timeout_ms + 1u) * 1000u / (uint64_t)W25Q128_READY_POLL_US;

    if (polls < 1u)
    {
        polls = 1u;
    }
    if (polls > 0xFFFFFFFFu)
    {
        polls = 0xFFFFFFFFu;
    }
    return (uint32_t)polls;
}

int w25q128_init(const w25q128_bus_t *bus, void *ctx)
{
    (void)ctx;
    if (!w25q128_bus_ok(bus))
    {
        return W25Q128_ERR_ARG;
    }
    return W25Q128_OK;
}

int w25q128_wait_ready(const w25q128_bus_t *bus, void *ctx, uint32_t timeout_ms)
{
    uint32_t start = 0u;
    uint32_t polls = 0u;
    uint32_t budget;
    int have_clock;

    if (!w25q128_bus_ok(bus))
    {
        return W25Q128_ERR_ARG;
    }

    have_clock = (bus->millis != NULL);
    budget = have_clock ? W25Q128_POLL_HARD_LIMIT : w25q128_poll_budget(timeout_ms);
    if (have_clock)
    {
        start = bus->millis(ctx);
    }

    for (;;)
    {
        uint8_t tx[2];
        uint8_t rx[2];
        int ret;

        tx[0] = W25Q128_CMD_READ_STATUS1;
        tx[1] = 0xFFu;
        rx[0] = 0u;
        rx[1] = 0u;

        /* 每次查询都是独立 CS 事务：两次查询之间片选释放，总线不被独占。 */
        bus->cs(ctx, 1);
        ret = w25q128_xfer(bus, ctx, tx, rx, 2u);
        bus->cs(ctx, 0);
        if (ret != W25Q128_OK)
        {
            return ret;
        }

        if ((rx[1] & 0x01u) == 0u)
        {
            return W25Q128_OK; /* WIP=0 */
        }

        polls++;
        if (have_clock)
        {
            /*
             * 无符号差处理 32 位毫秒回绕；>= 而非 ==，超时后返回时也不会漏判。
             * timeout_ms==0 时仍查询了一次，忙则立即超时。
             */
            if (((uint32_t)(bus->millis(ctx) - start)) >= timeout_ms)
            {
                return W25Q128_ERR_BUSY_TIMEOUT;
            }
        }
        else if (polls >= budget)
        {
            return W25Q128_ERR_BUSY_TIMEOUT;
        }

        if (polls >= budget)
        {
            /* millis 路径的硬上限；正常毫秒时钟会远早于此触发超时。 */
            return W25Q128_ERR_BUSY_TIMEOUT;
        }
    }
}

int w25q128_read_jedec(const w25q128_bus_t *bus, void *ctx, uint8_t id[3])
{
    uint8_t tx[4];
    uint8_t rx[4];
    uint32_t jedec;
    int ret;

    if (!w25q128_bus_ok(bus) || (id == NULL))
    {
        return W25Q128_ERR_ARG;
    }

    tx[0] = W25Q128_CMD_JEDEC_ID;
    tx[1] = 0xFFu;
    tx[2] = 0xFFu;
    tx[3] = 0xFFu;
    rx[0] = 0u;
    rx[1] = 0u;
    rx[2] = 0u;
    rx[3] = 0u;

    bus->cs(ctx, 1);
    ret = w25q128_xfer(bus, ctx, tx, rx, 4u);
    bus->cs(ctx, 0);
    if (ret != W25Q128_OK)
    {
        return ret;
    }

    id[0] = rx[1];
    id[1] = rx[2];
    id[2] = rx[3];

    jedec = ((uint32_t)id[0] << 16) | ((uint32_t)id[1] << 8) | (uint32_t)id[2];
    if (jedec != W25Q128_JEDEC_EXPECT)
    {
        /* id 已填入实际值，便于自检记录 g_m1_w25q_jedec 后判断失配。 */
        return W25Q128_ERR_JEDEC;
    }
    return W25Q128_OK;
}

int w25q128_read(const w25q128_bus_t *bus, void *ctx, uint32_t addr,
                 uint8_t *data, uint16_t len)
{
    uint8_t cmd[4];
    uint8_t dummy[4];
    uint16_t offset = 0u;
    int ret;

    if (!w25q128_bus_ok(bus))
    {
        return W25Q128_ERR_ARG;
    }
    if (len == 0u)
    {
        return W25Q128_OK;
    }
    if (data == NULL)
    {
        return W25Q128_ERR_ARG;
    }
    if ((addr >= W25Q128_CAPACITY_BYTES) ||
        ((uint32_t)len > (W25Q128_CAPACITY_BYTES - addr)))
    {
        return W25Q128_ERR_RANGE;
    }

    cmd[0] = W25Q128_CMD_READ_DATA;
    cmd[1] = (uint8_t)(addr >> 16);
    cmd[2] = (uint8_t)(addr >> 8);
    cmd[3] = (uint8_t)addr;
    dummy[0] = 0u;
    dummy[1] = 0u;
    dummy[2] = 0u;
    dummy[3] = 0u;

    bus->cs(ctx, 1);
    ret = w25q128_xfer(bus, ctx, cmd, dummy, 4u);
    while ((ret == W25Q128_OK) && (offset < len))
    {
        uint16_t chunk = (uint16_t)(len - offset);
        if (chunk > (uint16_t)sizeof(s_dummy_ff))
        {
            chunk = (uint16_t)sizeof(s_dummy_ff);
        }
        ret = w25q128_xfer(bus, ctx, s_dummy_ff, data + offset, chunk);
        offset = (uint16_t)(offset + chunk);
    }
    bus->cs(ctx, 0);

    return ret;
}

int w25q128_erase_sector(const w25q128_bus_t *bus, void *ctx, uint32_t addr)
{
    uint8_t cmd[4];
    uint8_t dummy[4];
    int ret;

    if (!w25q128_bus_ok(bus))
    {
        return W25Q128_ERR_ARG;
    }
    if (addr >= W25Q128_CAPACITY_BYTES)
    {
        return W25Q128_ERR_RANGE;
    }
    if ((addr % W25Q128_SECTOR_SIZE) != 0u)
    {
        return W25Q128_ERR_ALIGN;
    }

    /* 只查一次 WIP；若器件仍在上一笔操作中忙，立即返回，由调用方稍后重试。 */
    ret = w25q128_wait_ready(bus, ctx, 0u);
    if (ret != W25Q128_OK)
    {
        return ret;
    }

    ret = w25q128_write_enable(bus, ctx);
    if (ret != W25Q128_OK)
    {
        return ret;
    }

    cmd[0] = W25Q128_CMD_SECTOR_ERASE;
    cmd[1] = (uint8_t)(addr >> 16);
    cmd[2] = (uint8_t)(addr >> 8);
    cmd[3] = (uint8_t)addr;
    dummy[0] = 0u;
    dummy[1] = 0u;
    dummy[2] = 0u;
    dummy[3] = 0u;

    bus->cs(ctx, 1);
    ret = w25q128_xfer(bus, ctx, cmd, dummy, 4u);
    bus->cs(ctx, 0);
    if (ret != W25Q128_OK)
    {
        return ret;
    }

    /* 4 KiB 扇区擦除典型 45 ms、最大 400 ms；超时不得报告成功。 */
    return w25q128_wait_ready(bus, ctx, W25Q128_ERASE_TIMEOUT_MS);
}

int w25q128_page_program(const w25q128_bus_t *bus, void *ctx, uint32_t addr,
                         const uint8_t *data, uint16_t len)
{
    uint8_t cmd[4];
    uint8_t dummy[64];
    uint16_t offset = 0u;
    int ret;

    if (!w25q128_bus_ok(bus))
    {
        return W25Q128_ERR_ARG;
    }
    if ((len == 0u) || (data == NULL))
    {
        return W25Q128_ERR_ARG;
    }
    if (addr >= W25Q128_CAPACITY_BYTES)
    {
        return W25Q128_ERR_RANGE;
    }
    if (len > W25Q128_PAGE_SIZE)
    {
        return W25Q128_ERR_PAGE_CROSS;
    }
    if (((addr % W25Q128_PAGE_SIZE) + (uint32_t)len) > W25Q128_PAGE_SIZE)
    {
        /* 芯片会在页内回绕覆盖页首，这里拒绝而不是静默回绕。 */
        return W25Q128_ERR_PAGE_CROSS;
    }
    if ((uint32_t)len > (W25Q128_CAPACITY_BYTES - addr))
    {
        return W25Q128_ERR_RANGE;
    }

    ret = w25q128_wait_ready(bus, ctx, 0u);
    if (ret != W25Q128_OK)
    {
        return ret;
    }

    ret = w25q128_write_enable(bus, ctx);
    if (ret != W25Q128_OK)
    {
        return ret;
    }

    cmd[0] = W25Q128_CMD_PAGE_PROGRAM;
    cmd[1] = (uint8_t)(addr >> 16);
    cmd[2] = (uint8_t)(addr >> 8);
    cmd[3] = (uint8_t)addr;
    dummy[0] = 0u;

    bus->cs(ctx, 1);
    ret = w25q128_xfer(bus, ctx, cmd, dummy, 4u);
    while ((ret == W25Q128_OK) && (offset < len))
    {
        uint16_t chunk = (uint16_t)(len - offset);
        if (chunk > (uint16_t)sizeof(dummy))
        {
            chunk = (uint16_t)sizeof(dummy);
        }
        ret = w25q128_xfer(bus, ctx, data + offset, dummy, chunk);
        offset = (uint16_t)(offset + chunk);
    }
    bus->cs(ctx, 0);
    if (ret != W25Q128_OK)
    {
        return ret;
    }

    /* 256 B 页编程典型 0.7 ms、最大 3 ms；等待期间每 100 us 左右查一次状态。 */
    return w25q128_wait_ready(bus, ctx, W25Q128_PROGRAM_TIMEOUT_MS);
}

int w25q128_verify(const w25q128_bus_t *bus, void *ctx, uint32_t addr,
                   const uint8_t *expected, uint16_t len)
{
    uint8_t buf[64];
    uint16_t offset = 0u;
    int ret;

    if (!w25q128_bus_ok(bus))
    {
        return W25Q128_ERR_ARG;
    }
    if (len == 0u)
    {
        return W25Q128_OK;
    }
    if (expected == NULL)
    {
        return W25Q128_ERR_ARG;
    }
    if ((addr >= W25Q128_CAPACITY_BYTES) ||
        ((uint32_t)len > (W25Q128_CAPACITY_BYTES - addr)))
    {
        return W25Q128_ERR_RANGE;
    }

    while (offset < len)
    {
        uint16_t chunk = (uint16_t)(len - offset);
        if (chunk > (uint16_t)sizeof(buf))
        {
            chunk = (uint16_t)sizeof(buf);
        }
        ret = w25q128_read(bus, ctx, addr + (uint32_t)offset, buf, chunk);
        if (ret != W25Q128_OK)
        {
            return ret;
        }
        if (memcmp(buf, expected + offset, chunk) != 0)
        {
            return W25Q128_ERR_VERIFY;
        }
        offset = (uint16_t)(offset + chunk);
    }

    return W25Q128_OK;
}
