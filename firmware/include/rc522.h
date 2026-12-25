/*
 * MFRC522（RC522 SPI 版）驱动核——纯 C，不含 HAL / RTOS / stdio。
 *
 * 分层：通过注入 rc522_bus_t 访问 SPI（cs/transfer）与毫秒时钟（millis），
 *       BSP( bsp_rfid ) 提供真实 HAL SPI1 与 PG7(CS)/PG6(RST) 实现，主机测试用假总线模型。
 * 引脚依据：docs/03 §2（SCK/MISO/MOSI=PB3/PB4/PB5 共用 SPI1，NSS/SDA=PG7，RST=PG6，草案待核）。
 * 契约：UID 为 4/7/10 字节大写十六进制（docs/04 §31）。首版实现 4 字节单卡（REQA + 防冲突 +
 *       BCC 校验）；7/10 字节级联卡只读到第一级 4 字节，级联与选卡留待后续，头文件明示局限。
 *
 * SPI 帧格式（MFRC522 数据手册 §8.1.2）：
 *   地址字节 = (reg<<1)&0x7E；读时再置 bit7=0x80。写寄存器=地址字节+数据，读寄存器=地址字节+0x00。
 *   SPI 模式 0，MSB first；单次寄存器事务只在 CS 有效期内完成（本驱动用 2 字节 transfer）。
 *
 * 语义约定：
 *   - 每次 API 内部完成 片选拉低→传输→拉高；失败路径也释放 CS。
 *   - 驱动不持有总线：调用方（Bus 任务）保证同一时刻只有本驱动在 SPI1 上活动，并在事务前
 *     确保其他从设备（Flash PB14）片选为高。
 *   - bus->millis 可空：为 NULL 时超时退化为固定轮询次数预算（紧轮询，非墙钟）。
 */
#ifndef RC522_H
#define RC522_H

#include <stdint.h>

/* VersionReg 期望值（MFRC522 为 0x91/0x92；0x88 为克隆，按失配报错）。 */
#define RC522_VERSION_1 0x91u
#define RC522_VERSION_2 0x92u

/* 级联 UID 最大字节数（4/7/10）。 */
#define RC522_UID_MAX 10u

/* 寻卡/寄存器轮询超时（毫秒）；实际单次寻卡 <50ms。 */
#define RC522_TIMEOUT_MS 50u
/* 无 millis 时的轮询次数预算（防无界循环）。 */
#define RC522_POLL_BUDGET 200000u

typedef enum
{
    RC522_OK = 0,
    RC522_ERR_ARG = -1,       /* 空指针/参数非法 */
    RC522_ERR_BUS = -2,       /* SPI 传输错误 */
    RC522_ERR_TIMEOUT = -3,   /* 无卡应答/寄存器命令超时 */
    RC522_ERR_VERSION = -4,   /* VersionReg 非 0x91/0x92 */
    RC522_ERR_BCC = -5,       /* 防冲突 BCC 校验失败 */
    RC522_ERR_COLLISION = -6  /* 位冲突（多卡/干扰） */
} rc522_err_t;

typedef struct
{
    void (*cs)(void *ctx, int active);                          /* active=1 拉低选中，0 释放；可为空则视为恒选中 */
    int (*transfer)(void *ctx, const uint8_t *tx, uint8_t *rx, uint16_t len); /* 全双工，返回0成功 */
    uint32_t (*millis)(void *ctx);                              /* 单调毫秒，可为 NULL */
} rc522_bus_t;

/* 软复位 + 定时器/ASK/模式配置 + 天线开启。0=成功。 */
int rc522_init(const rc522_bus_t *bus, void *ctx);

/* 读 VersionReg 并校验 0x91/0x92。成功时 *ver 写入实际值。 */
int rc522_read_version(const rc522_bus_t *bus, void *ctx, uint8_t *ver);

/*
 * 寻卡并读 UID：REQA(0x26) 唤醒 → 防冲突(0x93 0x20) → 取 4 字节 UID + 校验 BCC。
 * 成功：uid[0..3] 写入、*uid_len=4、返回 RC522_OK。
 * 无卡：返回 RC522_ERR_TIMEOUT。BCC 失配：RC522_ERR_BCC。位冲突：RC522_ERR_COLLISION。
 * 局限：7/10 字节级联卡仅返回第一级 4 字节（cascade tag 形如 0x88），完整级联待后续。
 */
int rc522_read_uid(const rc522_bus_t *bus, void *ctx, uint8_t uid[RC522_UID_MAX], uint8_t *uid_len);

/* 低层寄存器读写（主机测试与诊断用）。 */
int rc522_read_reg(const rc522_bus_t *bus, void *ctx, uint8_t reg, uint8_t *val);
int rc522_write_reg(const rc522_bus_t *bus, void *ctx, uint8_t reg, uint8_t val);

/* MFRC522 寄存器地址（供测试/诊断引用）。 */
#define RC522_REG_COMMAND    0x01u
#define RC522_REG_COMIRQ     0x04u
#define RC522_REG_ERROR      0x06u
#define RC522_REG_FIFODATA   0x09u
#define RC522_REG_FIFOLEVEL  0x0Au
#define RC522_REG_BITFRAMING 0x0Du
#define RC522_REG_COLL       0x0Eu
#define RC522_REG_TXCONTROL  0x14u
#define RC522_REG_VERSION    0x37u

#endif /* RC522_H */
