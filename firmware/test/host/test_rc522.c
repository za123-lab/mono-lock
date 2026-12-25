/*
 * test_rc522.c — MFRC522 驱动核主机单元测试（gcc，假 SPI 模型）。
 * 覆盖：寄存器地址编码读写、软复位+版本读取/失配、寻卡+防冲突 UID（含 BCC 失配、位冲突、
 *       无卡超时）、传输错误传播、CS 事务成对释放、参数边界。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "rc522.h"

static int g_checks;
static int g_failures;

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

#define FREG_MAX 64

typedef struct
{
    uint8_t regs[FREG_MAX];
    uint8_t command;

    uint8_t fifo[64];
    int fifo_len;
    uint8_t fifo_out[64];
    int fifo_out_len;

    uint8_t comirq;
    uint8_t error;

    int cs_active;
    int cs_low_count;
    int cs_high_count;
    int cs_violation;

    int transfer_calls;
    int xfer_err_on_call;
    int xfer_err_rc;

    int32_t now_ms;
    int32_t ms_per_transfer;

    /* 卡模型 */
    uint8_t uid[4];
    int no_card;      /* 1=无卡（寻卡超时） */
    int bad_bcc;      /* 1=BCC 变异 */
    int short_frame;
    int collision;    /* 1=防冲突报位冲突 */
} fake_t;

static void fake_reset(fake_t *f)
{
    memset(f, 0, sizeof(*f));
    f->regs[RC522_REG_VERSION] = 0x91u; /* 默认 MFRC522 v1 */
    f->uid[0] = 0xDEu;
    f->uid[1] = 0xADu;
    f->uid[2] = 0xBEu;
    f->uid[3] = 0xEFu;
}

static void fake_transceive_exec(fake_t *f)
{
    if (f->no_card != 0)
    {
        f->comirq = 0x01u; /* 仅 TimerIrq：无卡 */
        return;
    }
    if ((f->fifo_len >= 1) && (f->fifo[0] == 0x26u))
    {
        f->fifo_out[0] = 0x04u; /* ATQA */
        f->fifo_out[1] = 0x00u;
        f->fifo_out_len = 2;
        f->comirq = 0x20u; /* RxIRq */
        return;
    }
    if ((f->fifo_len >= 2) && (f->fifo[0] == 0x93u) && (f->fifo[1] == 0x20u))
    {
        uint8_t bcc = (uint8_t)(f->uid[0] ^ f->uid[1] ^ f->uid[2] ^ f->uid[3]);
        int i;
        if (f->bad_bcc != 0)
        {
            bcc = (uint8_t)(bcc ^ 0xFFu);
        }
        for (i = 0; i < 4; i++)
        {
            f->fifo_out[i] = f->uid[i];
        }
        f->fifo_out[4] = bcc;
        f->fifo_out_len = f->short_frame ? 4 : 5;
        f->comirq = 0x20u;
        f->error = (f->collision != 0) ? 0x08u : 0x00u;
        return;
    }
    f->comirq = 0x01u; /* 无匹配命令 */
}

static uint8_t fake_read_reg(fake_t *f, uint8_t reg)
{
    if (reg == RC522_REG_VERSION)
    {
        return f->regs[RC522_REG_VERSION];
    }
    if (reg == RC522_REG_COMIRQ)
    {
        return f->comirq;
    }
    if (reg == RC522_REG_ERROR)
    {
        return f->error;
    }
    if (reg == RC522_REG_FIFOLEVEL)
    {
        return (uint8_t)f->fifo_out_len;
    }
    if (reg == RC522_REG_FIFODATA)
    {
        uint8_t v = 0u;
        if (f->fifo_out_len > 0)
        {
            v = f->fifo_out[0];
            memmove(&f->fifo_out[0], &f->fifo_out[1], (size_t)(f->fifo_out_len - 1));
            f->fifo_out_len--;
        }
        return v;
    }
    if (reg == RC522_REG_COMMAND)
    {
        return f->command;
    }
    if (reg < FREG_MAX)
    {
        return f->regs[reg];
    }
    return 0u;
}

static void fake_write_reg(fake_t *f, uint8_t reg, uint8_t val)
{
    if (reg == RC522_REG_COMMAND)
    {
        if (val == 0x0Fu)
        {
            f->command = 0u; /* 软复位完成：PowerDown 清零 */
            f->comirq = 0u;
        }
        else
        {
            f->command = val;
        }
        return;
    }
    if (reg == RC522_REG_FIFOLEVEL)
    {
        if ((val & 0x80u) != 0u)
        {
            f->fifo_len = 0;
            f->fifo_out_len = 0;
            f->comirq = 0u;
        }
        return;
    }
    if (reg == RC522_REG_FIFODATA)
    {
        if (f->fifo_len < (int)sizeof(f->fifo))
        {
            f->fifo[f->fifo_len] = val;
            f->fifo_len++;
        }
        return;
    }
    if (reg == RC522_REG_BITFRAMING)
    {
        f->regs[reg] = val;
        if ((val & 0x80u) != 0u)
        {
            fake_transceive_exec(f); /* StartSend 触发发送 */
        }
        return;
    }
    if (reg < FREG_MAX)
    {
        f->regs[reg] = val;
    }
}

static void fake_cs(void *ctx, int active)
{
    fake_t *f = (fake_t *)ctx;

    if (active != 0)
    {
        if (f->cs_active != 0)
        {
            f->cs_violation++;
        }
        f->cs_active = 1;
        f->cs_low_count++;
    }
    else
    {
        if (f->cs_active == 0)
        {
            f->cs_violation++;
        }
        f->cs_active = 0;
        f->cs_high_count++;
    }
}

static int fake_transfer(void *ctx, const uint8_t *tx, uint8_t *rx, uint16_t len)
{
    fake_t *f = (fake_t *)ctx;
    uint8_t addrbyte;
    uint8_t reg;

    f->transfer_calls++;
    f->now_ms += f->ms_per_transfer;
    if ((f->xfer_err_on_call != 0) && (f->transfer_calls == f->xfer_err_on_call))
    {
        return f->xfer_err_rc;
    }
    if (f->cs_active == 0)
    {
        f->cs_violation++;
    }
    if (len != 2u)
    {
        return -1; /* 本驱动只用 2 字节寄存器事务 */
    }
    addrbyte = tx[0];
    reg = (uint8_t)((addrbyte & 0x7Eu) >> 1); /* bit7 为读标志 */
    rx[0] = 0u;
    if ((addrbyte & 0x80u) != 0u)
    {
        rx[1] = fake_read_reg(f, reg);
    }
    else
    {
        fake_write_reg(f, reg, tx[1]);
        rx[1] = 0u;
    }
    return 0;
}

static uint32_t fake_millis(void *ctx)
{
    fake_t *f = (fake_t *)ctx;
    return (uint32_t)f->now_ms;
}

static rc522_bus_t make_bus(fake_t *f, int with_millis)
{
    rc522_bus_t bus;
    (void)f;
    bus.cs = fake_cs;
    bus.transfer = fake_transfer;
    bus.millis = (with_millis != 0) ? fake_millis : NULL;
    return bus;
}

static void test_reg_addr(void)
{
    fake_t f;
    rc522_bus_t bus;
    uint8_t v = 0u;

    fake_reset(&f);
    bus = make_bus(&f, 1);

    /* 写普通寄存器后读回：验证地址编码 ((reg<<1)&0x7E)|read<<7。 */
    CHECK(rc522_write_reg(&bus, &f, 0x12u, 0xA5u) == RC522_OK);
    CHECK(f.regs[0x12] == 0xA5u);
    CHECK(rc522_read_reg(&bus, &f, 0x12u, &v) == RC522_OK);
    CHECK(v == 0xA5u);
    CHECK(f.cs_low_count == 2);
    CHECK(f.cs_high_count == 2);
    CHECK(f.cs_active == 0);
    CHECK(f.cs_violation == 0);

    /* 参数边界。 */
    CHECK(rc522_write_reg(NULL, &f, 0x01u, 0u) == RC522_ERR_ARG);
    CHECK(rc522_read_reg(&bus, &f, 0x01u, NULL) == RC522_ERR_ARG);
    bus.transfer = NULL;
    CHECK(rc522_write_reg(&bus, &f, 0x01u, 0u) == RC522_ERR_ARG);
}

static void test_version(void)
{
    fake_t f;
    rc522_bus_t bus;
    uint8_t ver = 0u;

    fake_reset(&f);
    bus = make_bus(&f, 1);
    CHECK(rc522_read_version(&bus, &f, &ver) == RC522_OK);
    CHECK(ver == 0x91u);

    /* 克隆/异常版本：报 ERR_VERSION 但仍写回实际值。 */
    fake_reset(&f);
    f.regs[RC522_REG_VERSION] = 0x88u;
    CHECK(rc522_read_version(&bus, &f, &ver) == RC522_ERR_VERSION);
    CHECK(ver == 0x88u);

    CHECK(rc522_read_version(&bus, &f, NULL) == RC522_ERR_ARG);
}

static void test_init(void)
{
    fake_t f;
    rc522_bus_t bus;

    fake_reset(&f);
    bus = make_bus(&f, 1);
    /* 让软件复位轮询立即成功（fake 已在写 SoftReset 时把 command 清 0）。 */
    CHECK(rc522_init(&bus, &f) == RC522_OK);
    CHECK((f.regs[RC522_REG_TXCONTROL] & 0x03u) == 0x03u); /* 天线开 */
    CHECK(f.command == 0x00u);
    CHECK(f.cs_active == 0);
    CHECK(f.cs_violation == 0);

    /* 传输错误：初始化传播 ERR_BUS 且释放 CS。 */
    fake_reset(&f);
    f.xfer_err_on_call = 1;
    f.xfer_err_rc = -7;
    CHECK(rc522_init(&bus, &f) == RC522_ERR_BUS);
    CHECK(f.cs_active == 0);
}

static void test_read_uid_ok(void)
{
    fake_t f;
    rc522_bus_t bus;
    uint8_t uid[RC522_UID_MAX];
    uint8_t len = 0u;

    fake_reset(&f);
    bus = make_bus(&f, 1);
    CHECK(rc522_init(&bus, &f) == RC522_OK);
    CHECK(rc522_read_uid(&bus, &f, uid, &len) == RC522_OK);
    CHECK(len == 4u);
    CHECK((uid[0] == 0xDEu) && (uid[1] == 0xADu) && (uid[2] == 0xBEu) && (uid[3] == 0xEFu));
    CHECK(f.cs_active == 0);
    CHECK(f.cs_violation == 0);
}

static void test_read_uid_errors(void)
{
    fake_t f;
    rc522_bus_t bus;
    uint8_t uid[RC522_UID_MAX];
    uint8_t len = 0u;

    /* 无卡：REQA 超时 -> TIMEOUT。 */
    fake_reset(&f);
    f.no_card = 1;
    f.ms_per_transfer = 10;
    bus = make_bus(&f, 1);
    CHECK(rc522_init(&bus, &f) == RC522_OK);
    CHECK(rc522_read_uid(&bus, &f, uid, &len) == RC522_ERR_TIMEOUT);
    CHECK(f.cs_active == 0);

    /* BCC 失配 -> ERR_BCC。 */
    fake_reset(&f);
    f.bad_bcc = 1;
    bus = make_bus(&f, 1);
    CHECK(rc522_init(&bus, &f) == RC522_OK);
    CHECK(rc522_read_uid(&bus, &f, uid, &len) == RC522_ERR_BCC);

    /* 位冲突 -> ERR_COLLISION。 */
    fake_reset(&f);
    f.collision = 1;
    CHECK(rc522_read_uid(&bus, &f, uid, &len) == RC522_ERR_COLLISION);

    fake_reset(&f);
    f.short_frame = 1;
    CHECK(rc522_read_uid(&bus, &f, uid, &len) == RC522_ERR_TIMEOUT);

    /* 参数边界。 */
    CHECK(rc522_read_uid(&bus, &f, NULL, &len) == RC522_ERR_ARG);
    CHECK(rc522_read_uid(&bus, &f, uid, NULL) == RC522_ERR_ARG);

    /* 传输错误传播。 */
    fake_reset(&f);
    bus = make_bus(&f, 1);
    CHECK(rc522_init(&bus, &f) == RC522_OK);
    f.xfer_err_on_call = f.transfer_calls + 3; /* REQA 过程中出错 */
    f.xfer_err_rc = -9;
    CHECK(rc522_read_uid(&bus, &f, uid, &len) == RC522_ERR_BUS);
    CHECK(f.cs_active == 0);
}

/* 在正常读卡路径的每一次 SPI 事务分别注入一次故障。 */
static void test_uid_transfer_faults(void)
{
    fake_t f;
    rc522_bus_t bus = make_bus(&f, 1);
    uint8_t uid[RC522_UID_MAX];
    uint8_t len = 0u;
    int calls;
    int i;

    fake_reset(&f);
    CHECK(rc522_read_uid(&bus, &f, uid, &len) == RC522_OK);
    calls = f.transfer_calls;
    for (i = 1; i <= calls; i++)
    {
        fake_reset(&f);
        f.xfer_err_on_call = i;
        f.xfer_err_rc = -9;
        len = 0u;
        CHECK(rc522_read_uid(&bus, &f, uid, &len) == RC522_ERR_BUS);
        CHECK(len == 0u);
        CHECK(f.cs_active == 0 && f.cs_violation == 0);
    }
}

int main(void)
{
    test_reg_addr();
    test_version();
    test_init();
    test_read_uid_ok();
    test_read_uid_errors();
    test_uid_transfer_faults();

    printf("test_rc522: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
