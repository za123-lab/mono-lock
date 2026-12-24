/*
 * AT24C02 纯 C 驱动核（256 B，8 字节页写，地址 0x50，I2C1 共享总线）。
 *
 * 分层：本模块不包含 HAL，不直接访问寄存器；通过 at24c02_bus_t 注入 BSP。
 *       目标板由 bsp_i2c1.c 提供实现，主机测试使用假总线。
 * 引脚/地址依据：docs/03-引脚分配表.md（PB8/PB9，0x50；同总线另有 MPU6050 0x68、
 *       WM8978 0x1A，本驱动只访问 0x50，不扫描、不触碰其他从机）。
 * 时序依据：AT24C02 数据手册；页大小 8 B，写周期 tWR 最大 5 ms。
 */
#ifndef AT24C02_H
#define AT24C02_H

#include <stdint.h>

/* 器件容量与几何（AT24C02：2 Kbit = 256 B，8 B 页）。 */
#define AT24C02_CAPACITY_BYTES 256u
#define AT24C02_PAGE_SIZE 8u
#define AT24C02_ADDR_7BIT 0x50u
/* tWR 最大值 5 ms（datasheet AC characteristics）；每页写后等待 5 ms。 */
#define AT24C02_WRITE_CYCLE_MS 5u

/* 返回值：0 成功；负数失败。调用方按需区分错误类别。 */
typedef enum
{
    AT24C02_OK = 0,
    AT24C02_ERR_ARG = -1,          /* 空指针/长度非法/addr 越界 */
    AT24C02_ERR_NACK = -2,         /* 器件地址或数据阶段无 ACK（掉线/写保护/忙） */
    AT24C02_ERR_TIMEOUT = -3,      /* 总线时序超时（SCL 被拉低等） */
    AT24C02_ERR_BUS = -4,          /* 其他总线错误（注入、未知 BSP 错误） */
    AT24C02_ERR_VERIFY = -5        /* 写后读回不一致（可选校验接口） */
} at24c02_err_t;

/*
 * 注入总线接口。
 *  - write: len>0 时向器件发 START+地址(写)+mem_addr+data[len]+STOP，返回 0 表示全部
 *           字节得到 ACK；len==0 时仅发地址(写)探测 ACK（不发 mem_addr/data）。这是
 *           at24c02_probe() 使用的路径，BSP 用 HAL_I2C_IsDeviceReady 实现最直接。
 *           返回 AT24C02_ERR_NACK 表示从机未应答；AT24C02_ERR_TIMEOUT/BUS 表示线路
 *           或 BSP 错误；其他负值由驱动归一为 AT24C02_ERR_BUS。
 *  - read:  向器件发 START+地址(写)+mem_addr+重复 START+地址(读)+data[len]+STOP；
 *           返回 0 成功；错误码同上。若器件不存在，BSP 应尽量在探测阶段先以 ACK 判断。
 *  - delay_ms: 等待写周期（每页写后调用一次，5 ms）；写路径必填，probe/read 可为 NULL。
 * write/read 必填；write 返回的未知负值按总线错误处理。回调不做参数校验以外的重试。
 */
typedef struct
{
    int (*write)(void *ctx, uint8_t mem_addr, const uint8_t *data, uint16_t len);
    int (*read)(void *ctx, uint8_t mem_addr, uint8_t *data, uint16_t len);
    void (*delay_ms)(void *ctx, uint32_t ms);
} at24c02_bus_t;

/* 探测 0x50 是否 ACK：0=ACK；其他见 at24c02_err_t。不读写任何存储单元。 */
int at24c02_probe(const at24c02_bus_t *bus, void *ctx);

/*
 * 读 len 字节（len 可为 0 -> 立即成功；0 长度不做总线访问）。
 * 返回 0 成功；非法地址/空指针返回 AT24C02_ERR_ARG。
 */
int at24c02_read(const at24c02_bus_t *bus, void *ctx, uint8_t mem_addr,
                 uint8_t *data, uint16_t len);

/*
 * 写 len 字节。按 8 字节物理页边界拆分；每页写后等待 tWR=5 ms。
 * 跨页时逐页提交：若中途失败，已完成的页保留写入结果（无事务/回滚语义）。
 * 写路径要求 bus->delay_ms 非空，否则返回 AT24C02_ERR_ARG 且不发起总线访问。
 * len==0 立即成功；mem_addr+len 越过 256 B 返回 AT24C02_ERR_ARG 且不发起任何总线访问。
 * 返回 0 成功；否则返回首个错误。
 */
int at24c02_write(const at24c02_bus_t *bus, void *ctx, uint8_t mem_addr,
                  const uint8_t *data, uint16_t len);

/* 写后读回校验（写路径测试用；目标自检不调用）。返回 0 一致。 */
int at24c02_write_verify(const at24c02_bus_t *bus, void *ctx, uint8_t mem_addr,
                         const uint8_t *data, uint16_t len);

#endif /* AT24C02_H */
