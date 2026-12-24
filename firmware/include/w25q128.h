/*
 * W25Q128JV（16 MiB，128 Mbit）纯 C 驱动核。
 *
 * 分层：不包含 HAL、不直接访问寄存器；通过 w25q128_bus_t 注入 BSP。
 * 引脚依据：docs/03-引脚分配表.md（SPI1 SCK PB3 / MISO PB4 / MOSI PB5 / CS PB14）。
 * 默认只读识别：JEDEC 0x9F 期望 EF 40 18；目标自检不调用擦/写接口。
 *
 * 语义约定（重要）：
 *  - 驱动不持有总线；调用方负责 SPI1 互斥与片选独占（同总线还有 NRF24L01/RC522）。
 *  - 一次 API 调用内部完成 片选拉低→发命令/地址/数据→拉高；失败路径也会拉高 CS。
 *  - 读操作要求调用方保证器件空闲（一次只允许一个 Flash 事务在途）。
 *  - 擦除 4 KiB 扇区、页编程 256 B 由调用方按需拆分；页编程拒绝跨页。
 *    w25q128_erase_sector() 地址必须 4 KiB 对齐，w25q128_page_program() 长度 1..256
 *    且 (addr % 256)+len <= 256；不做隐式回绕或拆分。
 *  - 擦/写前后轮询状态寄存器 WIP；轮询次数由 timeout_ms 与 W25Q128_READY_POLL_US 决定。
 *    超时返回 W25Q128_ERR_BUSY_TIMEOUT，芯片可能仍在内部忙，调用方不得报告成功。
 */
#ifndef W25Q128_H
#define W25Q128_H

#include <stdint.h>

#define W25Q128_CAPACITY_BYTES (16u * 1024u * 1024u) /* 16 MiB */
#define W25Q128_PAGE_SIZE 256u
#define W25Q128_SECTOR_SIZE 4096u

/* 期望 JEDEC ID：Winbond EF，SPI 容量码 40h (128 Mbit)，18h 为 W25Q128JV 系列。 */
#define W25Q128_JEDEC_EXPECT 0xEF4018UL

/* 命令码（datasheet 8.1）。 */
#define W25Q128_CMD_WRITE_ENABLE 0x06u
#define W25Q128_CMD_READ_STATUS1 0x05u
#define W25Q128_CMD_READ_DATA 0x03u
#define W25Q128_CMD_PAGE_PROGRAM 0x02u
#define W25Q128_CMD_SECTOR_ERASE 0x20u
#define W25Q128_CMD_JEDEC_ID 0x9Fu

/* 轮询/超时参数（待实板测量；保守值）。 */
#define W25Q128_READY_POLL_US 100u   /* 每次 WIP 查询间隔 */
#define W25Q128_ERASE_TIMEOUT_MS 1000u /* 4 KiB 扇区擦除典型 45 ms，最大 400 ms */
#define W25Q128_PROGRAM_TIMEOUT_MS 100u /* 256 B 页编程典型 0.7 ms，最大 3 ms */

typedef enum
{
    W25Q128_OK = 0,
    W25Q128_ERR_ARG = -1,          /* 空指针、len 非法 */
    W25Q128_ERR_RANGE = -2,        /* 地址/长度越出 16 MiB */
    W25Q128_ERR_ALIGN = -3,        /* 扇区擦除地址未按 4 KiB 对齐 */
    W25Q128_ERR_PAGE_CROSS = -4,   /* 页编程跨 256 B 页边界或 len>256 */
    W25Q128_ERR_BUSY_TIMEOUT = -5, /* WIP 轮询超时 */
    W25Q128_ERR_SHORT = -6,        /* 总线传输不足 len（短包） */
    W25Q128_ERR_BUS = -7,          /* BSP/总线传输错误或注入错误 */
    W25Q128_ERR_JEDEC = -8,        /* JEDEC 非 EF 40 18 */
    W25Q128_ERR_VERIFY = -9        /* 读回校验不一致（可选接口） */
} w25q128_err_t;

/*
 * 注入总线接口：
 *  - cs(ctx, active)：active=1 拉低片选，active=0 释放；BSP 负责在事务前后加必要延时。
 *  - transfer(ctx, tx, rx, len)：全双工传输 len 字节，tx/rx 均由驱动提供非 NULL 缓冲。
 *    返回 0 表示完整传输 len 字节；非 0 表示失败。BSP 在 HAL_SPI_TransmitReceive
 *    超时/错误（含短包）时必须返回非 0：建议返回 W25Q128_ERR_SHORT（超时，数据未发完）
 *    或 W25Q128_ERR_BUS（其他错误）；驱动把 -1..-9 的负值原样传播，其余负值归一为
 *    W25Q128_ERR_BUS。驱动无法从“返回 0”判断短包，因此 BSP 不得在短缺时返回 0。
 *  - millis(ctx)：可选，单调毫秒计数（目标 BSP 用 HAL_GetTick，主机测试用假时钟）。
 *    提供时忙轮询按该时钟做真实毫秒截止（无符号回绕安全），这是目标板的默认路径；
 *    NULL 时退化为按 W25Q128_READY_POLL_US 换算的轮询次数预算（紧轮询，非墙钟超时）。
 *    不提供微秒延时回调：轮询间隔由状态寄存器 SPI 事务本身决定。
 */
typedef struct
{
    void (*cs)(void *ctx, int active);
    int (*transfer)(void *ctx, const uint8_t *tx, uint8_t *rx, uint16_t len);
    uint32_t (*millis)(void *ctx);
} w25q128_bus_t;

/* 总线/参数检查：bus、cs、transfer 非空；ctx 可为任意值（由 BSP 解释）。 */
int w25q128_init(const w25q128_bus_t *bus, void *ctx);

/*
 * 读 JEDEC ID（0x9F，3 字节），id[0] 为厂商 EF。
 * 返回 0 且与 W25Q128_JEDEC_EXPECT 一致；不匹配返回 W25Q128_ERR_JEDEC（id 仍填入实际值，
 * 便于自检记录 g_m1_w25q_jedec）；传输错误返回 BUS/SHORT。
 */
int w25q128_read_jedec(const w25q128_bus_t *bus, void *ctx, uint8_t id[3]);

/*
 * 读数据。addr 必须 < 16 MiB，len 不得跨越 16 MiB 末尾（越界返回 ERR_RANGE）。
 * len==0 立即成功。仅发 0x03，不写状态寄存器。
 */
int w25q128_read(const w25q128_bus_t *bus, void *ctx, uint32_t addr,
                 uint8_t *data, uint16_t len);

/*
 * 轮询状态寄存器 WIP 直到空闲或 timeout_ms 到期。
 * millis 存在时：从首次查询起按无符号毫秒差 >= timeout_ms 判定超时（回绕安全），
 *   并设硬上限防止 millis 卡死；timeout_ms==0 时仍查询一次，若忙立即超时。
 * millis 为 NULL 时：按 ceil((timeout_ms+1)*1000/W25Q128_READY_POLL_US) 次轮询预算
 *   判定超时（紧轮询，实际墙钟时间通常短于 timeout_ms，仅作无时钟回退）。
 * 每次状态查询都是独立的 CS 事务；调用方不得在整个擦写期间独占 SPI 总线互斥量，
 * 否则会违反 docs/11 §3“Flash 内部忙时释放总线”的约定。
 * 返回 OK / ERR_BUSY_TIMEOUT / 传输错误。
 */
int w25q128_wait_ready(const w25q128_bus_t *bus, void *ctx, uint32_t timeout_ms);

/*
 * 4 KiB 扇区擦除（0x20）。addr 必须 4 KiB 对齐。先等空闲，再 WREN，再擦除，
 * 再等 WIP 清除（W25Q128_ERASE_TIMEOUT_MS）。超时返回 ERR_BUSY_TIMEOUT。
 */
int w25q128_erase_sector(const w25q128_bus_t *bus, void *ctx, uint32_t addr);

/*
 * 256 B 页编程（0x02）。len 1..256，不得跨页；addr 不需页对齐（页内偏移允许）。
 * 先查询一次 WIP（忙则立即返回 ERR_BUSY_TIMEOUT，调用方应先 wait_ready），
 * 再 WREN，再发命令+地址+数据，再等 WIP 清除（W25Q128_PROGRAM_TIMEOUT_MS）。
 * 调用方负责整页以上数据的拆分与擦除。len==0 返回 ERR_ARG。
 */
int w25q128_page_program(const w25q128_bus_t *bus, void *ctx, uint32_t addr,
                         const uint8_t *data, uint16_t len);

/* 读回校验（写路径测试用；目标自检不调用）。data 需先由调用方读入。 */
int w25q128_verify(const w25q128_bus_t *bus, void *ctx, uint32_t addr,
                   const uint8_t *expected, uint16_t len);

#endif /* W25Q128_H */
