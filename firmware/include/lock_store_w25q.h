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
 *   - 所有 Flash 事务经注入的 lock_store_w25q_io_t（已协调的 SPI1 访问路径，01 在
 *     Bus 任务/共享 SPI1 仲裁中实现）完成：每次只选中 Flash（CS=PB14）、RC522（CS=PG7）
 *     不选中，Flash 忙时由实现释放总线。适配器自身不直接碰 HAL/GPIO，也不在未协调的
 *     情况下发起任何 Flash 事务。
 *   - 分区必须由 H1/01 核实并置 partition_confirmed=1；未确认时 init 直接失败，
 *     不读不写，绝不把未知区域或 AT24C02 当成空白区。
 *
 * 分区需求（交 01、H1 核实；核实前 partition_confirmed 必须保持 0）：
 *   - 扇区数：2 个 4 KiB 扇区（8 KiB），sector_count 必须等于 LOCK_STORE_W25Q_SECTOR_COUNT。
 *   - 布局：[base_addr, base_addr+4 KiB) 数据区（单槽帧）；
 *           [base_addr+4 KiB, base_addr+8 KiB) 已写标记扇区。
 *   - 容量：数据区 4096 B，其中帧头 16 B，载荷上限 4080 B（演示快照约 123~211 B）。
 *   - 对齐：base_addr 必须 4 KiB 对齐，整段不得越出 16 MiB。
 *   - 禁止占用范围：
 *       [0x000000, 0x00100000) 前 1 MiB：docs/11 资源账本「事件环初始 1 MiB」预算；
 *       [0x00E00000, 0x01000000) 末尾 2 MiB：docs/11 资源账本「末尾 2 MiB 暂保留」，
 *       其中 0x00FFF000 为 M1 自检扇区（docs/32、m1_selftest.c）。
 *     因此允许区间为 [0x00100000, 0x00E00000 - 8 KiB]，且 base_addr 4 KiB 对齐。
 *   - 核区依据：docs/03 §5「W25Q128 读 ID、隔离区擦写及与 RC522 并发回归」尚未勾选；
 *     docs/32 §3.2 明确当前无已核隔离区；只读 JEDEC 不能证明空闲。H1 需先查已有占用
 *     记录，实测 JEDEC EF 40 18、隔离区擦写、与 RC522 并发互斥后，才可填 base_addr 并
 *     置 partition_confirmed=1。未核实时 init 返回 ERR_UNCONFIRMED，不发起任何 Flash 事务。
 *
 * 首次写入前先编程标记扇区；之后即使数据扇区被擦除/半写，read 也返回「有内容但损坏(0)」
 * 而不是「空白(1)」，从而避免损坏后被 lock_access 当成首次启动而装载演示默认权限。
 * 数据区与标记扇区都全 0xFF 且本实例未发生过写失败，才判为空白。
 *
 * 保存失败/重载语义与 lock_store_frame.h 一致：write 全部编程+校验成功才返回 0；失败置
 * frame.write_failed，后续 read 返回 ERR 而不是 NOTFOUND，01 重载失败必须保持失败关闭。
 *
 * 01 注入示例（初始化前调用；未核实时 confirmed 必须保持 0）：
 *
 *   // 以下 4 个回调由 01 在 Bus 任务/已协调 SPI1 访问路径中实现，内部调用 w25q128 驱动。
 *   static int bus_flash_jedec(void *ctx, uint8_t id[3]);
 *   static int bus_flash_read(void *ctx, uint32_t addr, uint8_t *buf, uint16_t len);
 *   static int bus_flash_erase(void *ctx, uint32_t addr);
 *   static int bus_flash_program(void *ctx, uint32_t addr, const uint8_t *data, uint16_t len);
 *   static const lock_store_w25q_io_t s_store_io = {
 *       bus_flash_jedec, bus_flash_read, bus_flash_erase, bus_flash_program, NULL
 *   };
 *   static lock_store_w25q_t s_w25q;
 *   static lock_access_store_t s_store;
 *
 *   lock_store_w25q_cfg_t cfg;
 *   memset(&cfg, 0, sizeof(cfg));
 *   cfg.base_addr = 0x00100000u;                    // 仅 H1 核实空闲后填写
 *   cfg.sector_count = LOCK_STORE_W25Q_SECTOR_COUNT; // 2
 *   cfg.partition_confirmed = 0u;                   // 未核实保持 0：拒绝访问、不擦写
 *   cfg.io = &s_store_io;
 *   if ((lock_store_w25q_init(&s_w25q, &cfg) == LOCK_STORE_W25Q_OK) &&
 *       (lock_store_w25q_bind_store(&s_w25q, &s_store) == LOCK_STORE_W25Q_OK))
 *   {
 *       lock_integ_set_access_store(&s_store);      // 必须在 lock_integ_loop 初始化前
 *   }
 */

#define LOCK_STORE_W25Q_SECTOR_SIZE       W25Q128_SECTOR_SIZE
#define LOCK_STORE_W25Q_DATA_SECTORS      1u
#define LOCK_STORE_W25Q_MARK_SECTORS      1u
#define LOCK_STORE_W25Q_SECTOR_COUNT      (LOCK_STORE_W25Q_DATA_SECTORS + LOCK_STORE_W25Q_MARK_SECTORS)
#define LOCK_STORE_W25Q_CAPACITY          (LOCK_STORE_W25Q_DATA_SECTORS * LOCK_STORE_W25Q_SECTOR_SIZE)
#define LOCK_STORE_W25Q_RESERVED_HEAD     (1u * 1024u * 1024u) /* 事件环预算：前 1 MiB */
#define LOCK_STORE_W25Q_RESERVED_TAIL     (2u * 1024u * 1024u) /* 末尾 2 MiB（含 M1 0xFFF000） */

typedef enum
{
    LOCK_STORE_W25Q_OK = 0,
    LOCK_STORE_W25Q_ERR_ARG = -1,         /* 空指针/缺回调 */
    LOCK_STORE_W25Q_ERR_UNCONFIRMED = -2, /* 分区未核实：拒绝访问任何 Flash 地址 */
    LOCK_STORE_W25Q_ERR_GEOMETRY = -3,    /* 对齐/扇区数/容量非法 */
    LOCK_STORE_W25Q_ERR_OVERLAP = -4,     /* 与已知保留/占用区重叠 */
    LOCK_STORE_W25Q_ERR_BUSY = -5,        /* 适配器重入 */
    LOCK_STORE_W25Q_ERR_FLASH = -7,       /* Flash 读/擦/写/JEDEC 失败 */
    LOCK_STORE_W25Q_ERR_VERIFY = -8,      /* 写后读回不一致 */
    LOCK_STORE_W25Q_ERR_CAP = -9          /* 内容超出容量/调用方缓冲 */
} lock_store_w25q_err_t;

/*
 * 已协调的 SPI1 访问路径（01 注入，内部可提交给 Bus 任务）。
 * 每个回调返回 0=成功、<0=失败；实现必须保证：
 *   - 同一时刻只选中一个 SPI1 从设备，执行 Flash 事务前 RC522 片选（PG7）为高；
 *   - Flash 内部擦/写忙时释放 SPI1 总线并轮询状态（docs/11 §3）；
 *   - 失败/超时路径释放片选，不把未完成事务报成功。
 * 适配器不保存 SPI1 锁，也不跨回调持有总线，RC522 读卡可在相邻回调之间插入。
 */
typedef struct
{
    int (*jedec)(void *ctx, uint8_t id[3]);
    int (*read)(void *ctx, uint32_t addr, uint8_t *buf, uint16_t len);
    int (*erase_sector)(void *ctx, uint32_t addr);
    int (*page_program)(void *ctx, uint32_t addr, const uint8_t *data, uint16_t len);
    void *ctx;
} lock_store_w25q_io_t;

typedef struct
{
    /* 隔离区（必须由 H1/01 核实后填写并置 confirmed=1）。 */
    uint32_t base_addr;          /* 4 KiB 对齐 */
    uint16_t sector_count;       /* 必须为 2（1 数据扇区 + 1 标记扇区） */
    uint8_t  partition_confirmed;/* 0=未核实（init 失败，不访问 Flash） */

    const lock_store_w25q_io_t *io; /* 已协调 SPI1 访问路径（见上） */
} lock_store_w25q_cfg_t;

typedef struct
{
    lock_store_w25q_cfg_t cfg;
    uint32_t data_addr;          /* 数据区起始 */
    uint32_t mark_addr;          /* 已写标记扇区起始 */
    uint32_t capacity;           /* 数据区可写字节（4096） */
    uint8_t  ready;              /* 1=分区/几何校验通过 */
    uint8_t  busy;               /* 1=当前有事务在途（重入保护） */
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
