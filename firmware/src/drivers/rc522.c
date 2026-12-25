/*
 * MFRC522 驱动核实现（纯 C）。语义、帧格式与边界见 rc522.h。
 *
 * 关键时序对齐参考工程（C51/AT89C52 版 rc522.c，已实测可寻卡）：
 *   - 收发 PcdComMF522：写 ComIEnReg=irqEn|0x80（TRANSCEIVE 用 0x77），清 ComIrqReg bit7，
 *     写命令后 SetBitMask(BitFramingReg,0x80) 启动，轮询 ComIrqReg 等 TimerIRq(0x01) 或
 *     waitFor=0x30(RxIRq|IdleIRq)，再按 ErrorReg&0x1B 判定，读 FIFO；
 *   - 初始化：ModeReg=0x3D、TReload L=30/H=0、TMode=0x8D、TPrescaler=0x3E、TxASK=0x40、
 *     RxSelReg=0x86、RFCfgReg=0x7F（最大增益），天线关→开；
 *   - 寻卡前：清 Status2Reg bit3(Crypto1)、设 BitFramingReg=0x07、重开天线 TxControlReg|0x03；
 *   - 防冲突前：清 Status2Reg bit3、BitFramingReg=0x00、清/置 CollReg bit7。
 */
#include <stddef.h>
#include "rc522.h"

/* 寄存器地址（rc522.h 已暴露常用项，这里补内部使用的）。 */
#define RC522_REG_COMIEN        0x02u
#define RC522_REG_DIVIRQ        0x05u
#define RC522_REG_STATUS1       0x07u
#define RC522_REG_STATUS2       0x08u
#define RC522_REG_CONTROL       0x0Cu
#define RC522_REG_MODE_REG      0x11u
#define RC522_REG_TXASK         0x15u
#define RC522_REG_RXSEL         0x17u
#define RC522_REG_RFCFG         0x26u
#define RC522_REG_TMODE         0x2Au
#define RC522_REG_TPRESCALER    0x2Bu
#define RC522_REG_TRELOAD_H     0x2Cu
#define RC522_REG_TRELOAD_L     0x2Du
#define RC522_REG_CRC_RESULT_H  0x21u
#define RC522_REG_CRC_RESULT_L  0x22u

#define RC522_CMD_IDLE        0x00u
#define RC522_CMD_TRANSCEIVE  0x0Cu
#define RC522_CMD_SOFTRESET   0x0Fu
#define RC522_CMD_CALCCRC     0x03u

#define RC522_COMIRQ_TIMER    0x01u
#define RC522_COMIRQ_RXI      0x20u
#define RC522_COMIRQ_IDLE     0x10u
#define RC522_ERR_MASK        0x1Bu   /* ProtocolErr|ParityErr|CollErr|BufferOvfl */
#define RC522_ERR_COLLERR     0x08u

#define RC522_MAXRLEN         18u

static int rc522_bus_ok(const rc522_bus_t *bus)
{
    return (bus != NULL) && (bus->transfer != NULL);
}

/* 地址字节：写=((reg<<1)&0x7E)，读再置 bit7。 */
static uint8_t rc522_addr_byte(uint8_t reg, int read)
{
    return (uint8_t)((((uint8_t)(reg << 1)) & 0x7Eu) | (read != 0 ? 0x80u : 0x00u));
}

int rc522_write_reg(const rc522_bus_t *bus, void *ctx, uint8_t reg, uint8_t val)
{
    uint8_t tx[2];
    uint8_t rx[2];
    int ret;

    if (!rc522_bus_ok(bus))
    {
        return RC522_ERR_ARG;
    }
    tx[0] = rc522_addr_byte(reg, 0);
    tx[1] = val;
    rx[0] = 0u;
    rx[1] = 0u;
    if (bus->cs != NULL)
    {
        bus->cs(ctx, 1);
    }
    ret = bus->transfer(ctx, tx, rx, 2u);
    if (bus->cs != NULL)
    {
        bus->cs(ctx, 0);
    }
    return (ret == 0) ? RC522_OK : RC522_ERR_BUS;
}

int rc522_read_reg(const rc522_bus_t *bus, void *ctx, uint8_t reg, uint8_t *val)
{
    uint8_t tx[2];
    uint8_t rx[2];
    int ret;

    if ((!rc522_bus_ok(bus)) || (val == NULL))
    {
        return RC522_ERR_ARG;
    }
    tx[0] = rc522_addr_byte(reg, 1);
    tx[1] = 0xFFu;
    rx[0] = 0u;
    rx[1] = 0u;
    if (bus->cs != NULL)
    {
        bus->cs(ctx, 1);
    }
    ret = bus->transfer(ctx, tx, rx, 2u);
    if (bus->cs != NULL)
    {
        bus->cs(ctx, 0);
    }
    if (ret != 0)
    {
        return RC522_ERR_BUS;
    }
    *val = rx[1];
    return RC522_OK;
}

static int rc522_set_bit(const rc522_bus_t *bus, void *ctx, uint8_t reg, uint8_t mask)
{
    uint8_t v = 0u;
    int rc = rc522_read_reg(bus, ctx, reg, &v);
    if (rc != RC522_OK)
    {
        return rc;
    }
    return rc522_write_reg(bus, ctx, reg, (uint8_t)(v | mask));
}

static int rc522_clear_bit(const rc522_bus_t *bus, void *ctx, uint8_t reg, uint8_t mask)
{
    uint8_t v = 0u;
    int rc = rc522_read_reg(bus, ctx, reg, &v);
    if (rc != RC522_OK)
    {
        return rc;
    }
    return rc522_write_reg(bus, ctx, reg, (uint8_t)(v & (uint8_t)(~mask)));
}

/* 软复位：写 CommandReg=SoftReset，等待 PowerDown(bit4) 清零。 */
static int rc522_soft_reset(const rc522_bus_t *bus, void *ctx)
{
    uint32_t start = 0u;
    uint32_t polls = 0u;
    int have_clock = (bus->millis != NULL);
    int rc;

    rc = rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_SOFTRESET);
    if (rc != RC522_OK)
    {
        return rc;
    }
    if (have_clock)
    {
        start = bus->millis(ctx);
    }
    for (;;)
    {
        uint8_t v = 0u;
        rc = rc522_read_reg(bus, ctx, RC522_REG_COMMAND, &v);
        if (rc != RC522_OK)
        {
            return rc;
        }
        if ((v & 0x10u) == 0u)
        {
            return RC522_OK;
        }
        polls++;
        if (have_clock)
        {
            if ((uint32_t)(bus->millis(ctx) - start) >= RC522_TIMEOUT_MS)
            {
                return RC522_ERR_TIMEOUT;
            }
        }
        else if (polls >= RC522_POLL_BUDGET)
        {
            return RC522_ERR_TIMEOUT;
        }
    }
}

int rc522_init(const rc522_bus_t *bus, void *ctx)
{
    int rc;

    if (!rc522_bus_ok(bus))
    {
        return RC522_ERR_ARG;
    }
    rc = rc522_soft_reset(bus, ctx);
    if (rc != RC522_OK)
    {
        return rc;
    }
    /* 初始化寄存器（对齐参考工程 PcdReset + M500PcdConfigISOType('A')）。 */
    if ((rc522_write_reg(bus, ctx, RC522_REG_MODE_REG, 0x3Du) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_TRELOAD_L, 30u) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_TRELOAD_H, 0u) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_TMODE, 0x8Du) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_TPRESCALER, 0x3Eu) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_TXASK, 0x40u) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_RXSEL, 0x86u) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_RFCFG, 0x7Fu) != RC522_OK))
    {
        return RC522_ERR_BUS;
    }
    /* 天线关→开（每次切换尽量留有间隔；此处依赖后续寻卡前再次置位）。 */
    if ((rc522_clear_bit(bus, ctx, RC522_REG_TXCONTROL, 0x03u) != RC522_OK) ||
        (rc522_set_bit(bus, ctx, RC522_REG_TXCONTROL, 0x03u) != RC522_OK))
    {
        return RC522_ERR_BUS;
    }
    return RC522_OK;
}

int rc522_read_version(const rc522_bus_t *bus, void *ctx, uint8_t *ver)
{
    uint8_t v = 0u;
    int rc;

    if (ver == NULL)
    {
        return RC522_ERR_ARG;
    }
    rc = rc522_read_reg(bus, ctx, RC522_REG_VERSION, &v);
    if (rc != RC522_OK)
    {
        return rc;
    }
    *ver = v;
    if ((v != RC522_VERSION_1) && (v != RC522_VERSION_2))
    {
        return RC522_ERR_VERSION;
    }
    return RC522_OK;
}

/*
 * 与卡片收发（对齐参考 PcdComMF522）。命令固定为 PCD_TRANSCEIVE。
 * out 至少 RC522_MAXRLEN 字节；*out_bits 返回位长。无卡/超时返回 RC522_ERR_TIMEOUT。
 */
static int rc522_pcd_com(const rc522_bus_t *bus, void *ctx,
                         const uint8_t *in, uint8_t in_len,
                         uint8_t *out, uint16_t *out_bits)
{
    uint8_t irqen = 0x77u;
    uint8_t waitfor = 0x30u; /* RxIRq | IdleIRq */
    uint32_t polls = 2000u;
    uint8_t n = 0u;
    uint8_t err = 0u;
    uint8_t i;
    int rc;

    if (out_bits != NULL)
    {
        *out_bits = 0u;
    }
    rc = rc522_write_reg(bus, ctx, RC522_REG_COMIEN, (uint8_t)(irqen | 0x80u));
    if (rc == RC522_OK)
    {
        rc = rc522_clear_bit(bus, ctx, RC522_REG_COMIRQ, 0x80u);
    }
    if (rc == RC522_OK)
    {
        rc = rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_IDLE);
    }
    if (rc == RC522_OK)
    {
        rc = rc522_set_bit(bus, ctx, RC522_REG_FIFOLEVEL, 0x80u);
    }
    if (rc != RC522_OK)
    {
        return rc;
    }
    for (i = 0u; i < in_len; i++)
    {
        if (rc522_write_reg(bus, ctx, RC522_REG_FIFODATA, in[i]) != RC522_OK)
        {
            return RC522_ERR_BUS;
        }
    }
    if (rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_TRANSCEIVE) != RC522_OK)
    {
        return RC522_ERR_BUS;
    }
    if (rc522_set_bit(bus, ctx, RC522_REG_BITFRAMING, 0x80u) != RC522_OK)
    {
        return RC522_ERR_BUS;
    }

    /* 轮询 ComIrqReg：等 TimerIRq(0x01) 或 RxIRq/IdleIRq(waitfor)。 */
    for (;;)
    {
        if (rc522_read_reg(bus, ctx, RC522_REG_COMIRQ, &n) != RC522_OK)
        {
            (void)rc522_clear_bit(bus, ctx, RC522_REG_BITFRAMING, 0x80u);
            return RC522_ERR_BUS;
        }
        if ((n & RC522_COMIRQ_TIMER) != 0u)
        {
            break;
        }
        if ((n & waitfor) != 0u)
        {
            break;
        }
        polls--;
        if (polls == 0u)
        {
            break;
        }
    }
    if (rc522_clear_bit(bus, ctx, RC522_REG_BITFRAMING, 0x80u) != RC522_OK)
    {
        (void)rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_IDLE);
        return RC522_ERR_BUS;
    }

    if (polls == 0u)
    {
        (void)rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_IDLE);
        return RC522_ERR_TIMEOUT;
    }

    if (rc522_read_reg(bus, ctx, RC522_REG_ERROR, &err) != RC522_OK)
    {
        return RC522_ERR_BUS;
    }
    if ((err & RC522_ERR_MASK) == 0u)
    {
        /* 无卡：TimerIRq 且使能，参考工程判 MI_NOTAGERR。 */
        if ((n & irqen & RC522_COMIRQ_TIMER) != 0u)
        {
            (void)rc522_set_bit(bus, ctx, RC522_REG_CONTROL, 0x80u);
            (void)rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_IDLE);
            return RC522_ERR_TIMEOUT;
        }
        if (out_bits != NULL)
        {
            uint8_t level = 0u;
            uint8_t ctrl = 0u;
            if ((rc522_read_reg(bus, ctx, RC522_REG_FIFOLEVEL, &level) != RC522_OK) ||
                (rc522_read_reg(bus, ctx, RC522_REG_CONTROL, &ctrl) != RC522_OK))
            {
                (void)rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_IDLE);
                return RC522_ERR_BUS;
            }
            {
                uint8_t lastbits = (uint8_t)(ctrl & 0x07u);
                *out_bits = (lastbits != 0u) ? (uint16_t)(((uint16_t)level - 1u) * 8u + lastbits)
                                             : (uint16_t)((uint16_t)level * 8u);
            }
            if (level == 0u)
            {
                level = 1u;
            }
            if (level > RC522_MAXRLEN)
            {
                level = RC522_MAXRLEN;
            }
            for (i = 0u; i < level; i++)
            {
                if (rc522_read_reg(bus, ctx, RC522_REG_FIFODATA, &out[i]) != RC522_OK)
                {
                    (void)rc522_set_bit(bus, ctx, RC522_REG_CONTROL, 0x80u);
                    (void)rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_IDLE);
                    return RC522_ERR_BUS;
                }
            }
        }
        rc = rc522_set_bit(bus, ctx, RC522_REG_CONTROL, 0x80u);
        if (rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_IDLE) != RC522_OK)
        {
            return RC522_ERR_BUS;
        }
        return rc;
    }

    (void)rc522_set_bit(bus, ctx, RC522_REG_CONTROL, 0x80u);
    (void)rc522_write_reg(bus, ctx, RC522_REG_COMMAND, RC522_CMD_IDLE);
    return ((err & RC522_ERR_COLLERR) != 0u) ? RC522_ERR_COLLISION : RC522_ERR_BUS;
}

/* 寻卡 REQA/WUPA（对齐参考 PcdRequest）。成功返回 RC522_OK 并写 tag_type[2]（ATQA）。 */
static int rc522_request(const rc522_bus_t *bus, void *ctx, uint8_t req_code, uint8_t tag_type[2])
{
    uint8_t buf[RC522_MAXRLEN];
    uint16_t bits = 0u;
    int rc;

    if ((rc522_clear_bit(bus, ctx, RC522_REG_STATUS2, 0x08u) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_BITFRAMING, 0x07u) != RC522_OK) ||
        (rc522_set_bit(bus, ctx, RC522_REG_TXCONTROL, 0x03u) != RC522_OK))
    {
        return RC522_ERR_BUS;
    }

    buf[0] = req_code;
    rc = rc522_pcd_com(bus, ctx, buf, 1u, buf, &bits);
    if (rc != RC522_OK)
    {
        return rc;
    }
    if (bits != 0x10u)
    {
        return RC522_ERR_TIMEOUT; /* 未收到完整 ATQA(2 字节) */
    }
    tag_type[0] = buf[0];
    tag_type[1] = buf[1];
    return RC522_OK;
}

/* 防冲突读 4 字节 UID（对齐参考 PcdAnticoll）。 */
static int rc522_anticoll(const rc522_bus_t *bus, void *ctx, uint8_t snr[5])
{
    uint8_t buf[RC522_MAXRLEN];
    uint16_t bits = 0u;
    uint8_t check = 0u;
    uint8_t i;
    int rc;

    if ((rc522_clear_bit(bus, ctx, RC522_REG_STATUS2, 0x08u) != RC522_OK) ||
        (rc522_write_reg(bus, ctx, RC522_REG_BITFRAMING, 0x00u) != RC522_OK) ||
        (rc522_clear_bit(bus, ctx, RC522_REG_COLL, 0x80u) != RC522_OK))
    {
        return RC522_ERR_BUS;
    }

    buf[0] = 0x93u; /* PICC_ANTICOLL1 */
    buf[1] = 0x20u;
    rc = rc522_pcd_com(bus, ctx, buf, 2u, buf, &bits);
    if ((rc == RC522_OK) && (bits != 40u))
    {
        rc = RC522_ERR_TIMEOUT; /* 仅接受完整的 4 字节 UID 和 1 字节 BCC */
    }
    if (rc == RC522_OK)
    {
        for (i = 0u; i < 4u; i++)
        {
            snr[i] = buf[i];
            check = (uint8_t)(check ^ buf[i]);
        }
        if (check != buf[4])
        {
            rc = RC522_ERR_BCC;
        }
    }
    if (rc522_set_bit(bus, ctx, RC522_REG_COLL, 0x80u) != RC522_OK)
    {
        return RC522_ERR_BUS;
    }
    return rc;
}

int rc522_read_uid(const rc522_bus_t *bus, void *ctx, uint8_t uid[RC522_UID_MAX], uint8_t *uid_len)
{
    uint8_t tag_type[2];
    uint8_t snr[5];
    int rc;

    if ((!rc522_bus_ok(bus)) || (uid == NULL) || (uid_len == NULL))
    {
        return RC522_ERR_ARG;
    }
    /* REQA(0x26) + 防冲突：实测可连续读取同一静止卡；此处不做 SELECT/HALT。 */
    rc = rc522_request(bus, ctx, 0x26u, tag_type);
    if (rc != RC522_OK)
    {
        return rc;
    }
    rc = rc522_anticoll(bus, ctx, snr);
    if (rc != RC522_OK)
    {
        return rc;
    }
    uid[0] = snr[0];
    uid[1] = snr[1];
    uid[2] = snr[2];
    uid[3] = snr[3];
    *uid_len = 4u;
    return RC522_OK;
}
