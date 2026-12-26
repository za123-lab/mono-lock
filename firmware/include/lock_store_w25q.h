#ifndef LOCK_STORE_W25Q_H
#define LOCK_STORE_W25Q_H

#include <stdint.h>
#include "w25q128.h"
#include "lock_access.h"
#include "lock_store_frame.h"

/*
 * lock_store_w25q — 人员凭据快照的 W25Q128 隔离区存储适配器（Agent 02 / L2）。
 *
 * 定位（docs/32 §3.2、§6、§8）：
 *   - 只实现 lock_store_medium_t 的 read/write（及便捷绑定到 lock_store_frame），
 *     不重写 lock_access / lock_store_frame / w25q128 驱动。
 *   - 复用 w25q128 驱动核；SPI1 共享总线（W25Q128 CS=PB14、RC522 CS=PG7）由调用方
 *     注入的 bus_lock/bus_unlock 串行化。适配器不直接碰 HAL/GPIO，也不在未持锁时
 *     发起任何 Flash 事务。
 *   - 分区必须由 H1/01 核实并置 partition_confirmed=1；未确认时 init 直接失败，
 *     不读不写，绝不把未知区域或 AT24C02 当成空白区。
 *
 * 物理布局（由调用方按扇区给出，base_addr 必须 4 KiB 对齐）：
 *   [base_addr, base_addr + data_sectors*4KiB)   数据区（帧内容）
 *   [base_addr + data_sectors*4KiB, +4KiB)       已写标记扇区
 *   data_sectors = sector_count - 1；sector_count 允许 2..3（容量 4 KiB 或 8 KiB）。
 *   首次写入前先编程标记扇区；之后即使数据扇区被擦除/半写，read 也返回「有内容但损坏(0)」
 *   而不是「空白(1)」，从而避免损坏后被 lock_access 当成首次启动而装载演示默认权限。
 *   数据区与标记扇区都全 0xFF 才判为空白。
 *
 * 注意：01 集成后 lock_store_frame 已迁至 firmware/include + firmware/src/app，
 *   帧读写使用对象内静态有界缓冲（LOCK_STORE_FRAME_BUF_MAX=1024 B），不占任务栈。
 */

#define LOCK_STORE_W25Q_SECTOR_SIZE       W25Q128_SECTOR_SIZE
#define LOCK_STORE_W25Q_MIN_SECTORS       2u  /* 1 数据扇区 + 1 标记扇区 */
#define LOCK_STORE_W25Q_MAX_SECTORS       3u  /* 最多 2 数据扇区（8192 B = LOCK_STORE_MEDIUM_MAX）+ 1 标记 */
/* docs/11 §资源账本：W25Q128 末尾 2 MiB 暂保留；M1 自检实际使用最后 4 KiB（0xFFF000）。 */
#define LOCK_STORE_W25Q_RESERVED_TAIL     (2u * 1024u * 1024u)

typedef enum
{
    LOCK_STORE_W25Q_OK = 0,
    LOCK_STORE_W25Q_ERR_ARG = -1,         /* 空指针/缺回调/驱动初始化失败 */
    LOCK_STORE_W25Q_ERR_UNCONFIRMED = -2, /* 分区未核实：拒绝访问任何 Flash 地址 */
    LOCK_STORE_W25Q_ERR_GEOMETRY = -3,    /* 对齐/扇区数/容量非法 */
    LOCK_STORE_W25Q_ERR_OVERLAP = -4,     /* 与已知保留/占用区重叠 */
    LOCK_STORE_W25Q_ERR_BUSY = -5,        /* 适配器重入 */
    LOCK_STORE_W25Q_ERR_LOCK = -6,        /* 总线锁获取失败 */
    LOCK_STORE_W25Q_ERR_FLASH = -7,       /* Flash 读/擦/写/ID 失败 */
    LOCK_STORE_W25Q_ERR_VERIFY = -8,      /* 写后读回不一致 */
    LOCK_STORE_W25Q_ERR_CAP = -9          /* 内容超出调用方缓冲容量 */
} lock_store_w25q_err_t;

typedef struct
{
    /* 隔离区（必须由 H1/01 核实后填写并置 confirmed=1）。 */
    uint32_t base_addr;          /* 4 KiB 对齐 */
    uint16_t sector_count;       /* 2..3：数据扇区 + 1 标记扇区 */
    uint8_t  partition_confirmed;/* 0=未核实（init 失败，不访问 Flash） */

    const w25q128_bus_t *bus;    /* 注入 W25Q128 驱动核的总线（bsp_spi1_bus 或测试假总线） */
    void *bus_ctx;

    /* SPI1 总线协调钩子（由 01 在 Bus 任务/互斥层实现）：
     *   lock 返回 0 表示取得 SPI1 事务权且已确保 RC522 片选(PG7)拉高/不选中；
     *   非 0 表示失败（适配器返回错误，不发起 Flash 事务）。
     *   两者必须同时非 NULL；unlock 与 lock 成对调用（失败路径也释放）。 */
    int (*bus_lock)(void *ctx);
    void (*bus_unlock)(void *ctx);
    void *lock_ctx;
} lock_store_w25q_cfg_t;

typedef struct
{
    lock_store_w25q_cfg_t cfg;
    uint32_t data_addr;          /* 数据区起始 */
    uint32_t mark_addr;          /* 已写标记扇区起始 */
    uint32_t capacity;           /* 数据区可写字节（4096 或 8192） */
    uint8_t  ready;              /* 1=分区/几何校验通过 */
    uint8_t  busy;               /* 1=当前持有总线锁（重入保护） */
    lock_store_frame_t frame;    /* 供 bind_store 便捷使用 */
} lock_store_w25q_t;

/* 校验分区与回调并初始化适配器。失败返回负错误码且不发起任何 Flash 事务。 */
int lock_store_w25q_init(lock_store_w25q_t *w, const lock_store_w25q_cfg_t *cfg);

/* 填充介质抽象（read 语义：0=读到内容，1=全空白，<0=错误；write：0=成功，<0=失败）。 */
int lock_store_w25q_medium(lock_store_w25q_t *w, lock_store_medium_t *out);

/* 一步完成 medium -> lock_store_frame -> lock_access_store_t 绑定。
 * 注意：内部使用 lock_store_frame_t（单槽 fail-closed + CRC32）。 */
int lock_store_w25q_bind_store(lock_store_w25q_t *w, lock_access_store_t *out);

#endif /* LOCK_STORE_W25Q_H */
