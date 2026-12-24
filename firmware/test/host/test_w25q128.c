/*
 * test_w25q128.c — W25Q128JV 纯 C 驱动核主机单元测试（gcc，假 SPI Flash 模型）。
 * 覆盖：JEDEC ID 读取/失配/传输错误、读地址与长度边界、CS 事务成对释放、
 *       状态轮询（毫秒时钟、回绕、0 超时、无时钟预算）与超时、
 *       扇区擦除（对齐/范围/忙前检/写后超时）、页编程（跨页拒绝/分块/256 B 整页）、
 *       读回校验与未知错误归一。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "w25q128.h"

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

/* 假 Flash 存储模型：16 MiB 静态 BSS。 */
static uint8_t g_flash[W25Q128_CAPACITY_BYTES];

typedef struct
{
    uint8_t jedec[3];

    int cs_active;
    int cs_low_count;
    int cs_high_count;
    int cs_state_violation;
    int xfer_without_cs;

    int transfer_calls;
    int xfer_err_on_call;   /* 1 起计；0=不注入 */
    int xfer_err_rc;

    int tx_pos;
    uint8_t cmd;
    uint32_t addr;
    uint8_t write_enabled;
    int write_without_wren;

    uint8_t cmd_log[128];
    int cmd_log_n;

    uint32_t busy_reads_remaining; /* 还需返回 WIP=1 的次数 */
    uint32_t busy_after_op;        /* 擦/写命令发出后置入的忙读数 */
    int status_reads;
    uint32_t now_ms;
    uint32_t ms_per_status_read;
} fake_t;

static void fake_reset(fake_t *f)
{
    memset(f, 0, sizeof(*f));
    f->jedec[0] = 0xEFU;
    f->jedec[1] = 0x40U;
    f->jedec[2] = 0x18U;
}

static void fill_flash(uint32_t addr, uint32_t len, uint8_t value)
{
    memset(&g_flash[addr], value, len);
}

static void fake_cs(void *ctx, int active)
{
    fake_t *f = (fake_t *)ctx;

    if (active != 0)
    {
        if (f->cs_active != 0)
        {
            f->cs_state_violation++;
        }
        f->cs_active = 1;
        f->cs_low_count++;
        f->tx_pos = 0;
        f->cmd = 0U;
    }
    else
    {
        if (f->cs_active == 0)
        {
            f->cs_state_violation++;
        }
        f->cs_active = 0;
        f->cs_high_count++;
        f->tx_pos = 0;
    }
}

static int fake_transfer(void *ctx, const uint8_t *tx, uint8_t *rx, uint16_t len)
{
    fake_t *f = (fake_t *)ctx;
    uint16_t i;

    f->transfer_calls++;
    if ((f->xfer_err_on_call != 0) && (f->transfer_calls == f->xfer_err_on_call))
    {
        return f->xfer_err_rc;
    }
    if (f->cs_active == 0)
    {
        f->xfer_without_cs++;
    }

    for (i = 0U; i < len; i++)
    {
        int p = f->tx_pos;
        uint8_t out = 0xFFU;

        if (p == 0)
        {
            f->cmd = tx[0];
            if (f->cmd_log_n < (int)sizeof(f->cmd_log))
            {
                f->cmd_log[f->cmd_log_n] = f->cmd;
                f->cmd_log_n++;
            }
            f->addr = 0U;
            if (f->cmd == 0x06U)
            {
                f->write_enabled = 1U;
            }
        }
        else if (f->cmd == 0x9FU)
        {
            /* JEDEC ID：p=1..3 依次返回 EF 40 18。 */
            if ((p >= 1) && (p <= 3))
            {
                out = f->jedec[p - 1];
            }
        }
        else if (f->cmd == 0x05U)
        {
            /* 读状态寄存器 1：p=1 返回 WIP。 */
            if (p == 1)
            {
                int busy = 0;

                f->status_reads++;
                if (f->busy_reads_remaining > 0U)
                {
                    f->busy_reads_remaining--;
                    busy = 1;
                }
                f->now_ms += f->ms_per_status_read;
                out = (busy != 0) ? 0x01U : 0x00U;
            }
        }
        else if (f->cmd == 0x03U)
        {
            if (p <= 3)
            {
                f->addr = (f->addr << 8) | (uint32_t)tx[p];
            }
            else
            {
                out = g_flash[f->addr + (uint32_t)(p - 4)];
            }
        }
        else if (f->cmd == 0x02U)
        {
            if (p <= 3)
            {
                f->addr = (f->addr << 8) | (uint32_t)tx[p];
                if (p == 3)
                {
                    f->busy_reads_remaining = f->busy_after_op;
                }
            }
            else
            {
                if (f->write_enabled == 0U)
                {
                    f->write_without_wren++;
                }
                /* tx[i] 是本传输块的数据字节（tx_pos 是整笔事务内的累计位置）。 */
                g_flash[f->addr + (uint32_t)(p - 4)] = tx[i];
            }
        }
        else if (f->cmd == 0x20U)
        {
            if (p <= 3)
            {
                f->addr = (f->addr << 8) | (uint32_t)tx[p];
                if (p == 3)
                {
                    uint32_t base = f->addr & ~(W25Q128_SECTOR_SIZE - 1U);

                    if (f->write_enabled == 0U)
                    {
                        f->write_without_wren++;
                    }
                    fill_flash(base, W25Q128_SECTOR_SIZE, 0xFFU);
                    f->busy_reads_remaining = f->busy_after_op;
                    f->write_enabled = 0U;
                }
            }
            else
            {
                /* 擦除命令无后续数据字节，忽略。 */
            }
        }

        rx[i] = out;
        f->tx_pos++;
    }
    return 0;
}

static uint32_t fake_millis(void *ctx)
{
    fake_t *f = (fake_t *)ctx;

    return f->now_ms;
}

static w25q128_bus_t make_bus(fake_t *f, int with_millis)
{
    w25q128_bus_t bus;

    (void)f;
    bus.cs = fake_cs;
    bus.transfer = fake_transfer;
    bus.millis = (with_millis != 0) ? fake_millis : NULL;
    return bus;
}

static void test_constants_and_init(void)
{
    fake_t f;
    w25q128_bus_t bus;

    fake_reset(&f);
    bus = make_bus(&f, 1);

    CHECK(W25Q128_CAPACITY_BYTES == (16U * 1024U * 1024U));
    CHECK(W25Q128_PAGE_SIZE == 256U);
    CHECK(W25Q128_SECTOR_SIZE == 4096U);
    CHECK(W25Q128_JEDEC_EXPECT == 0xEF4018UL);

    CHECK(w25q128_init(&bus, &f) == W25Q128_OK);
    CHECK(w25q128_init(NULL, &f) == W25Q128_ERR_ARG);
    bus.cs = NULL;
    CHECK(w25q128_init(&bus, &f) == W25Q128_ERR_ARG);
    bus.cs = fake_cs;
    bus.transfer = NULL;
    CHECK(w25q128_init(&bus, &f) == W25Q128_ERR_ARG);
    CHECK(f.cs_low_count == 0); /* 初始化不发总线事务 */
}

static void test_jedec(void)
{
    fake_t f;
    w25q128_bus_t bus;
    uint8_t id[3];

    fake_reset(&f);
    bus = make_bus(&f, 1);

    memset(id, 0, sizeof(id));
    CHECK(w25q128_read_jedec(&bus, &f, id) == W25Q128_OK);
    CHECK((id[0] == 0xEFU) && (id[1] == 0x40U) && (id[2] == 0x18U));
    CHECK(f.cmd_log_n == 1);
    CHECK(f.cmd_log[0] == 0x9FU);
    CHECK(f.cs_low_count == 1);
    CHECK(f.cs_high_count == 1);
    CHECK(f.cs_active == 0);
    CHECK(f.cs_state_violation == 0);
    CHECK(f.xfer_without_cs == 0);

    /* 非 W25Q128JV：返回 ERR_JEDEC，但仍填入实际 ID 供自检记录。 */
    fake_reset(&f);
    f.jedec[0] = 0xC8U;
    f.jedec[1] = 0x40U;
    f.jedec[2] = 0x17U;
    CHECK(w25q128_read_jedec(&bus, &f, id) == W25Q128_ERR_JEDEC);
    CHECK((id[0] == 0xC8U) && (id[1] == 0x40U) && (id[2] == 0x17U));
    CHECK(f.cs_active == 0);

    /* 传输错误传播；未知错误归一为 BUS；失败路径也释放 CS。 */
    fake_reset(&f);
    f.xfer_err_on_call = 1;
    f.xfer_err_rc = W25Q128_ERR_SHORT;
    CHECK(w25q128_read_jedec(&bus, &f, id) == W25Q128_ERR_SHORT);
    CHECK(f.cs_active == 0);
    CHECK(f.cs_high_count == 1);

    fake_reset(&f);
    f.xfer_err_on_call = 1;
    f.xfer_err_rc = -55;
    CHECK(w25q128_read_jedec(&bus, &f, id) == W25Q128_ERR_BUS);
    CHECK(f.cs_active == 0);

    CHECK(w25q128_read_jedec(&bus, &f, NULL) == W25Q128_ERR_ARG);
    CHECK(w25q128_read_jedec(NULL, &f, id) == W25Q128_ERR_ARG);
}

static void test_read(void)
{
    fake_t f;
    w25q128_bus_t bus;
    uint8_t buf[200];
    uint16_t i;

    fake_reset(&f);
    bus = make_bus(&f, 1);
    for (i = 0U; i < 200U; i++)
    {
        g_flash[0x000100U + i] = (uint8_t)(i * 3U + 1U);
    }

    /* 正常读 8 字节：命令 0x03 + 3 字节地址，数据位于后续传输。 */
    memset(buf, 0, sizeof(buf));
    CHECK(w25q128_read(&bus, &f, 0x000100U, buf, 8U) == W25Q128_OK);
    for (i = 0U; i < 8U; i++)
    {
        CHECK(buf[i] == (uint8_t)(i * 3U + 1U));
    }
    CHECK(f.cmd_log_n == 1);
    CHECK(f.cmd_log[0] == 0x03U);
    CHECK(f.cs_low_count == 1);
    CHECK(f.cs_high_count == 1);
    CHECK(f.cs_active == 0);
    CHECK(f.transfer_calls == 2); /* 命令+地址 1 次 + 数据 8 B 1 次 */

    /* 长读 200 字节：一次 CS 事务内分 64+64+64+8 传输，CS 不中途释放。 */
    fake_reset(&f);
    memset(buf, 0, sizeof(buf));
    CHECK(w25q128_read(&bus, &f, 0x000100U, buf, 200U) == W25Q128_OK);
    CHECK(f.cs_low_count == 1);
    CHECK(f.cs_high_count == 1);
    CHECK(f.transfer_calls == 5); /* 1 次命令 + 4 次数据块 */
    for (i = 0U; i < 200U; i++)
    {
        CHECK(buf[i] == (uint8_t)(i * 3U + 1U));
    }

    /* 末地址边界：最后一字节可读；越界拒绝且不发事务。 */
    fake_reset(&f);
    g_flash[W25Q128_CAPACITY_BYTES - 1U] = 0x5AU;
    bus = make_bus(&f, 1);
    CHECK(w25q128_read(&bus, &f, W25Q128_CAPACITY_BYTES - 1U, buf, 1U) == W25Q128_OK);
    CHECK(buf[0] == 0x5AU);
    fake_reset(&f);
    CHECK(w25q128_read(&bus, &f, W25Q128_CAPACITY_BYTES - 1U, buf, 2U) == W25Q128_ERR_RANGE);
    CHECK(w25q128_read(&bus, &f, W25Q128_CAPACITY_BYTES, buf, 1U) == W25Q128_ERR_RANGE);
    CHECK(f.cs_low_count == 0);
    CHECK(w25q128_read(&bus, &f, 0U, buf, 0U) == W25Q128_OK);
    CHECK(f.cs_low_count == 0);
    CHECK(w25q128_read(&bus, &f, 0U, NULL, 4U) == W25Q128_ERR_ARG);
    CHECK(w25q128_read(NULL, &f, 0U, buf, 4U) == W25Q128_ERR_ARG);

    /* 数据阶段传输错误：错误返回并释放 CS。 */
    fake_reset(&f);
    f.xfer_err_on_call = 2;
    f.xfer_err_rc = W25Q128_ERR_SHORT;
    CHECK(w25q128_read(&bus, &f, 0x000100U, buf, 16U) == W25Q128_ERR_SHORT);
    CHECK(f.cs_active == 0);
    CHECK(f.cs_high_count == 1);
    CHECK(f.cs_state_violation == 0);
}

static void test_wait_ready(void)
{
    fake_t f;
    w25q128_bus_t bus;

    fake_reset(&f);
    bus = make_bus(&f, 1);

    /* 忙 3 次后空闲：4 次独立 CS 状态事务，返回 OK。 */
    f.busy_reads_remaining = 3U;
    CHECK(w25q128_wait_ready(&bus, &f, 100U) == W25Q128_OK);
    CHECK(f.status_reads == 4);
    CHECK(f.cs_low_count == 4);
    CHECK(f.cs_high_count == 4);
    CHECK(f.cs_active == 0);

    /* 毫秒超时：每次查询推进 10 ms，timeout=50 ms 时必超时返回 ERR_BUSY_TIMEOUT。 */
    fake_reset(&f);
    f.busy_reads_remaining = 1000U;
    f.ms_per_status_read = 10U;
    CHECK(w25q128_wait_ready(&bus, &f, 50U) == W25Q128_ERR_BUSY_TIMEOUT);
    CHECK(f.status_reads >= 5);
    CHECK(f.cs_active == 0);

    /* timeout_ms==0：仍查询一次；忙则立即超时，空闲则成功。 */
    fake_reset(&f);
    f.busy_reads_remaining = 1U;
    CHECK(w25q128_wait_ready(&bus, &f, 0U) == W25Q128_ERR_BUSY_TIMEOUT);
    CHECK(f.status_reads == 1);
    fake_reset(&f);
    f.busy_reads_remaining = 0U;
    CHECK(w25q128_wait_ready(&bus, &f, 0U) == W25Q128_OK);
    CHECK(f.status_reads == 1);

    /* 毫秒计数回绕：now 从 0xFFFFFFF0 起，每次 +10 ms，跨 0 后仍按无符号差超时。 */
    fake_reset(&f);
    f.now_ms = 0xFFFFFFF0U;
    f.ms_per_status_read = 10U;
    f.busy_reads_remaining = 1000U;
    CHECK(w25q128_wait_ready(&bus, &f, 50U) == W25Q128_ERR_BUSY_TIMEOUT);
    CHECK(f.now_ms < 0x00001000U); /* 确认假时钟确实跨过回绕 */
    fake_reset(&f);
    f.now_ms = 0xFFFFFFF0U;
    f.ms_per_status_read = 10U;
    f.busy_reads_remaining = 2U; /* 0xFFFFFFF4, 0xFFFFFFFE 忙，0x00000008 空闲 */
    CHECK(w25q128_wait_ready(&bus, &f, 100U) == W25Q128_OK);

    /* 无 millis：按 ceil((timeout+1)*1000/100) 次预算；timeout=1 -> 20 次。 */
    fake_reset(&f);
    bus = make_bus(&f, 0);
    f.busy_reads_remaining = 19U; /* 第 20 次查询空闲 */
    CHECK(w25q128_wait_ready(&bus, &f, 1U) == W25Q128_OK);
    CHECK(f.status_reads == 20);
    fake_reset(&f);
    f.busy_reads_remaining = 20U; /* 预算用尽仍忙 */
    CHECK(w25q128_wait_ready(&bus, &f, 1U) == W25Q128_ERR_BUSY_TIMEOUT);
    CHECK(f.status_reads == 20);

    /* 状态查询本身传输失败：错误传播并释放 CS。 */
    fake_reset(&f);
    bus = make_bus(&f, 1);
    f.xfer_err_on_call = 1;
    f.xfer_err_rc = W25Q128_ERR_SHORT;
    CHECK(w25q128_wait_ready(&bus, &f, 10U) == W25Q128_ERR_SHORT);
    CHECK(f.cs_active == 0);

    CHECK(w25q128_wait_ready(NULL, &f, 10U) == W25Q128_ERR_ARG);
}

static void test_erase_sector(void)
{
    fake_t f;
    w25q128_bus_t bus;

    fake_reset(&f);
    bus = make_bus(&f, 1);

    /* 对齐/范围检查：不发任何事务。 */
    CHECK(w25q128_erase_sector(&bus, &f, 0x000001U) == W25Q128_ERR_ALIGN);
    CHECK(w25q128_erase_sector(&bus, &f, 0x001FFFU) == W25Q128_ERR_ALIGN);
    CHECK(w25q128_erase_sector(&bus, &f, W25Q128_CAPACITY_BYTES) == W25Q128_ERR_RANGE);
    CHECK(f.cs_low_count == 0);
    CHECK(f.cmd_log_n == 0);

    /* 扇区擦除：只清 0x2000..0x2FFF，邻区不动；命令序列 0x05,0x06,0x20,0x05... */
    fill_flash(0x001000U, 0x4000U, 0xAAU);
    f.busy_after_op = 2U; /* 擦除命令后忙 2 次状态读 */
    CHECK(w25q128_erase_sector(&bus, &f, 0x00002000U) == W25Q128_OK);
    {
        uint32_t i;
        int all_ff = 1;
        for (i = 0U; i < W25Q128_SECTOR_SIZE; i++)
        {
            if (g_flash[0x00002000U + i] != 0xFFU)
            {
                all_ff = 0;
                break;
            }
        }
        CHECK(all_ff == 1);
    }
    CHECK(g_flash[0x00001FFFU] == 0xAAU);
    CHECK(g_flash[0x00003000U] == 0xAAU);
    CHECK(f.cmd_log_n == 6);       /* 05,06,20 + 写后 3 次状态查询(2 忙 1 空闲) */
    CHECK(f.cmd_log[0] == 0x05U);  /* 先查空闲 */
    CHECK(f.cmd_log[1] == 0x06U);  /* 写使能 */
    CHECK(f.cmd_log[2] == 0x20U);  /* 扇区擦除 */
    CHECK((f.cmd_log[3] == 0x05U) && (f.cmd_log[4] == 0x05U) && (f.cmd_log[5] == 0x05U));
    CHECK(f.status_reads == 1 + 3); /* 写前 1 次 + 写后 2 忙 1 空闲 */
    CHECK(f.write_without_wren == 0);
    CHECK(f.cs_state_violation == 0);
    CHECK(f.cs_active == 0);

    /* 写前器件仍忙：立即返回 ERR_BUSY_TIMEOUT，不发 WREN/擦除命令。 */
    fake_reset(&f);
    f.busy_reads_remaining = 1U;
    CHECK(w25q128_erase_sector(&bus, &f, 0x00002000U) == W25Q128_ERR_BUSY_TIMEOUT);
    CHECK(f.cmd_log_n == 1);
    CHECK(f.cmd_log[0] == 0x05U);

    /* 擦除后一直忙：等待超时返回 ERR_BUSY_TIMEOUT（不得报成功）。 */
    fake_reset(&f);
    f.busy_after_op = 100000U;
    f.ms_per_status_read = 100U;
    CHECK(w25q128_erase_sector(&bus, &f, 0x00002000U) == W25Q128_ERR_BUSY_TIMEOUT);
    CHECK(f.cs_active == 0);

    CHECK(w25q128_erase_sector(NULL, &f, 0x00002000U) == W25Q128_ERR_ARG);
}

static void test_page_program(void)
{
    fake_t f;
    w25q128_bus_t bus;
    uint8_t page[W25Q128_PAGE_SIZE];
    uint8_t big[200];
    uint16_t i;

    fake_reset(&f);
    bus = make_bus(&f, 1);
    memset(page, 0, sizeof(page));
    fill_flash(0x00040000U, 0x1000U, 0xFFU);

    /* 参数/边界：不发事务。 */
    CHECK(w25q128_page_program(&bus, &f, 0U, NULL, 4U) == W25Q128_ERR_ARG);
    CHECK(w25q128_page_program(&bus, &f, 0U, page, 0U) == W25Q128_ERR_ARG);
    CHECK(w25q128_page_program(&bus, &f, 0U, page, W25Q128_PAGE_SIZE + 1U) == W25Q128_ERR_PAGE_CROSS);
    CHECK(w25q128_page_program(&bus, &f, 0x000000FFU, page, 2U) == W25Q128_ERR_PAGE_CROSS); /* 跨页 */
    CHECK(w25q128_page_program(&bus, &f, 0x000000FFU, page, 1U) == W25Q128_OK); /* 页末单字节合法 */
    fake_reset(&f);
    CHECK(w25q128_page_program(&bus, &f, W25Q128_CAPACITY_BYTES, page, 1U) == W25Q128_ERR_RANGE);
    CHECK(f.cs_low_count == 0);

    /* 普通页内编程：0x06 -> 0x02 -> 轮询；数据与地址正确。 */
    fake_reset(&f);
    g_flash[0x00040000U + 0x10U] = 0xFFU;
    fill_flash(0x00040100U, 0x10U, 0xFFU);
    for (i = 0U; i < 16U; i++)
    {
        big[i] = (uint8_t)(0x80U + i);
    }
    CHECK(w25q128_page_program(&bus, &f, 0x00040100U, big, 16U) == W25Q128_OK);
    CHECK(f.cmd_log_n == 4);       /* 05,06,02 + 写后状态查询 */
    CHECK(f.cmd_log[0] == 0x05U);
    CHECK(f.cmd_log[1] == 0x06U);
    CHECK(f.cmd_log[2] == 0x02U);
    CHECK(f.cmd_log[3] == 0x05U);
    CHECK(memcmp(&g_flash[0x00040100U], big, 16U) == 0);
    CHECK(g_flash[0x000400FFU] == 0xFFU); /* 未误写邻页 */
    CHECK(f.write_without_wren == 0);
    CHECK(f.cs_state_violation == 0);
    CHECK(f.cs_active == 0);

    /* 整页 256 B：地址+命令 1 次传输，数据分 4 块（64×4）。 */
    fake_reset(&f);
    for (i = 0U; i < W25Q128_PAGE_SIZE; i++)
    {
        page[i] = (uint8_t)(i ^ 0xA5U);
    }
    CHECK(w25q128_page_program(&bus, &f, 0x00041000U, page, W25Q128_PAGE_SIZE) == W25Q128_OK);
    CHECK(memcmp(&g_flash[0x00041000U], page, W25Q128_PAGE_SIZE) == 0);
    CHECK(f.transfer_calls == 1 /* 写前状态查询 */ + 1 /* WREN */ +
                              1 /* 命令+地址 */ + 4 /* 64×4 数据 */ +
                              1 /* 写后状态查询 */);

    /* 200 B 页内编程（页边界内 addr=0x2000）：分块正确、不跨页。 */
    fake_reset(&f);
    for (i = 0U; i < 200U; i++)
    {
        big[i] = (uint8_t)(i + 7U);
    }
    fill_flash(0x00042000U, 0x200U, 0xFFU);
    CHECK(w25q128_page_program(&bus, &f, 0x00042000U, big, 200U) == W25Q128_OK);
    CHECK(memcmp(&g_flash[0x00042000U], big, 200U) == 0);
    CHECK(g_flash[0x00042000U + 200U] == 0xFFU);
    CHECK(f.write_without_wren == 0);

    /* 写前仍忙：立即返回 ERR_BUSY_TIMEOUT，不发 WREN/编程。 */
    fake_reset(&f);
    f.busy_reads_remaining = 1U;
    CHECK(w25q128_page_program(&bus, &f, 0x00040100U, big, 8U) == W25Q128_ERR_BUSY_TIMEOUT);
    CHECK(f.cmd_log_n == 1);
    CHECK(f.cmd_log[0] == 0x05U);

    /* 写后轮询超时：返回 ERR_BUSY_TIMEOUT，不报成功。 */
    fake_reset(&f);
    f.busy_after_op = 100000U;
    f.ms_per_status_read = 100U;
    CHECK(w25q128_page_program(&bus, &f, 0x00040100U, big, 8U) == W25Q128_ERR_BUSY_TIMEOUT);
    CHECK(f.cs_active == 0);

    CHECK(w25q128_page_program(NULL, &f, 0U, big, 1U) == W25Q128_ERR_ARG);
}

static void test_verify(void)
{
    fake_t f;
    w25q128_bus_t bus;
    uint8_t expected[150];
    uint16_t i;

    fake_reset(&f);
    bus = make_bus(&f, 1);
    for (i = 0U; i < 150U; i++)
    {
        expected[i] = (uint8_t)(i * 5U + 3U);
        g_flash[0x00050000U + i] = expected[i];
    }

    CHECK(w25q128_verify(&bus, &f, 0x00050000U, expected, 150U) == W25Q128_OK);
    CHECK(f.cs_low_count == 3); /* 每 64 B 一次独立读事务：64+64+22 */

    /* 不一致 -> ERR_VERIFY。 */
    expected[100] ^= 0x01U;
    CHECK(w25q128_verify(&bus, &f, 0x00050000U, expected, 150U) == W25Q128_ERR_VERIFY);
    expected[100] ^= 0x01U;

    /* 读传输错误传播。 */
    fake_reset(&f);
    f.xfer_err_on_call = 1;
    f.xfer_err_rc = W25Q128_ERR_SHORT;
    CHECK(w25q128_verify(&bus, &f, 0x00050000U, expected, 8U) == W25Q128_ERR_SHORT);
    CHECK(f.cs_active == 0);

    CHECK(w25q128_verify(&bus, &f, 0x00050000U, expected, 0U) == W25Q128_OK);
    CHECK(w25q128_verify(&bus, &f, 0x00050000U, NULL, 4U) == W25Q128_ERR_ARG);
    CHECK(w25q128_verify(&bus, &f, W25Q128_CAPACITY_BYTES - 4U, expected, 8U) == W25Q128_ERR_RANGE);
    CHECK(w25q128_verify(NULL, &f, 0U, expected, 4U) == W25Q128_ERR_ARG);
}

int main(void)
{
    test_constants_and_init();
    test_jedec();
    test_read();
    test_wait_ready();
    test_erase_sector();
    test_page_program();
    test_verify();

    printf("test_w25q128: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
