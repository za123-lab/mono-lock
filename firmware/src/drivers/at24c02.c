/*
 * AT24C02 纯 C 驱动核（无 HAL、无全局状态，可在主机用假总线测试）。
 *
 * 依据：AT24C02 数据手册（256 B、8 B 页、tWR 最大 5 ms）；
 *       docs/03-引脚分配表.md（I2C1 PB8/PB9、地址 0x50，仅访问该从机）；
 *       docs/11 §3（同一总线共享，禁止扫描；失败要有界并返回错误）。
 *
 * 只有 AT24C02_ADDR_7BIT 一个器件地址，驱动不发出任何其他地址。
 */
#include "at24c02.h"

#include <string.h>

/* 把总线回调返回值归一：已知错误码原样保留，其他负值视为总线错误。 */
static int at24c02_map_ret(int ret)
{
    if (ret == AT24C02_OK)
    {
        return AT24C02_OK;
    }
    if (ret <= AT24C02_ERR_ARG && ret >= AT24C02_ERR_VERIFY)
    {
        return ret;
    }
    return AT24C02_ERR_BUS;
}

static int at24c02_bus_ok(const at24c02_bus_t *bus)
{
    return (bus != NULL) && (bus->write != NULL) && (bus->read != NULL);
}

int at24c02_probe(const at24c02_bus_t *bus, void *ctx)
{
    if ((bus == NULL) || (bus->write == NULL))
    {
        return AT24C02_ERR_ARG;
    }

    /*
     * 仅地址写（len==0）探测 0x50 是否 ACK：不发存储单元地址，也不写任何字节。
     * 不扫描、不触碰同总线的 MPU6050(0x68)/WM8978(0x1A)。BSP 用
     * HAL_I2C_IsDeviceReady(0x50<<1) 实现该路径；假总线按注入的 NACK/超时返回。
     */
    return at24c02_map_ret(bus->write(ctx, 0u, NULL, 0u));
}

int at24c02_read(const at24c02_bus_t *bus, void *ctx, uint8_t mem_addr,
                 uint8_t *data, uint16_t len)
{
    if (!at24c02_bus_ok(bus))
    {
        return AT24C02_ERR_ARG;
    }
    if (len == 0u)
    {
        return AT24C02_OK;
    }
    if (data == NULL)
    {
        return AT24C02_ERR_ARG;
    }
    if (((uint32_t)mem_addr + (uint32_t)len) > AT24C02_CAPACITY_BYTES)
    {
        return AT24C02_ERR_ARG;
    }

    /* 单次连续读；24C02 支持当前地址递增并回绕到 0，长度已限制在容量内。 */
    return at24c02_map_ret(bus->read(ctx, mem_addr, data, len));
}

int at24c02_write(const at24c02_bus_t *bus, void *ctx, uint8_t mem_addr,
                  const uint8_t *data, uint16_t len)
{
    uint16_t offset = 0u;
    int ret;

    if (!at24c02_bus_ok(bus))
    {
        return AT24C02_ERR_ARG;
    }
    if (len == 0u)
    {
        return AT24C02_OK;
    }
    if (data == NULL)
    {
        return AT24C02_ERR_ARG;
    }
    if (((uint32_t)mem_addr + (uint32_t)len) > AT24C02_CAPACITY_BYTES)
    {
        return AT24C02_ERR_ARG;
    }
    /* tWR 必须被等待，否则下一笔写会在内部写周期内被 NACK/丢弃。 */
    if (bus->delay_ms == NULL)
    {
        return AT24C02_ERR_ARG;
    }

    /*
     * 24C02 页写缓冲只有 8 B：一次写超过页剩余空间时，芯片会在页内回绕并覆盖
     * 本页开头。所以按物理页边界拆分，每页单独发起写事务并在页后等待 tWR。
     * 已完成的页不回滚（逐页提交语义，见头文件）。
     */
    while (offset < len)
    {
        uint16_t addr = (uint16_t)((uint16_t)mem_addr + offset);
        uint16_t page_room = (uint16_t)(AT24C02_PAGE_SIZE - (addr % AT24C02_PAGE_SIZE));
        uint16_t chunk = (uint16_t)(len - offset);

        if (chunk > page_room)
        {
            chunk = page_room;
        }

        ret = at24c02_map_ret(bus->write(ctx, (uint8_t)addr, data + offset, chunk));
        if (ret != AT24C02_OK)
        {
            return ret;
        }

        /* 包括最后一页：返回时器件必须已完成内部写周期，调用方才能立刻读回。 */
        bus->delay_ms(ctx, AT24C02_WRITE_CYCLE_MS);
        offset = (uint16_t)(offset + chunk);
    }

    return AT24C02_OK;
}

int at24c02_write_verify(const at24c02_bus_t *bus, void *ctx, uint8_t mem_addr,
                         const uint8_t *data, uint16_t len)
{
    uint8_t buf[32];
    uint16_t offset = 0u;
    int ret;

    if (!at24c02_bus_ok(bus))
    {
        return AT24C02_ERR_ARG;
    }
    if (len == 0u)
    {
        return AT24C02_OK;
    }
    if (data == NULL)
    {
        return AT24C02_ERR_ARG;
    }
    if (((uint32_t)mem_addr + (uint32_t)len) > AT24C02_CAPACITY_BYTES)
    {
        return AT24C02_ERR_ARG;
    }

    ret = at24c02_write(bus, ctx, mem_addr, data, len);
    if (ret != AT24C02_OK)
    {
        return ret;
    }

    /* 分段读回，避免在任务栈上放 256 B 缓冲。 */
    while (offset < len)
    {
        uint16_t chunk = (uint16_t)(len - offset);
        if (chunk > (uint16_t)sizeof(buf))
        {
            chunk = (uint16_t)sizeof(buf);
        }
        ret = at24c02_read(bus, ctx, (uint8_t)((uint16_t)mem_addr + offset), buf, chunk);
        if (ret != AT24C02_OK)
        {
            return ret;
        }
        if (memcmp(buf, data + offset, chunk) != 0)
        {
            return AT24C02_ERR_VERIFY;
        }
        offset = (uint16_t)(offset + chunk);
    }

    return AT24C02_OK;
}
