/*
 * M1 板载存储/时钟自检（仅 -ExtraDefines M1_SELFTEST 测试构建调用）。
 *
 * 依次执行：
 *   1) 24C02：探测 0x50；读全片 256 B 原值到 RAM；在 0x10 起跨 8 B 页写 16 B 图案并
 *      读回校验；写回原值后全片读回与快照比对（还原）。结果输出为一行 "W ..."。
 *   2) W25Q128：读 JEDEC ID；仅检查末尾 4 KiB 扇区（0xFFF000）：
 *      全 0xFF -> 页编程测试图案（含跨页两段）并读回校验，保留数据待整板断电；
 *      非空且含测试魔数 -> 判定断电/复位后数据保留，随即擦除并全扇区读回校验 0xFF；
 *      非空且无魔数 -> 只读跳过，不擦不写。
 *   3) LSE/RTC 初始化与读秒（后备域首次写测量基准，见 bsp_rtc.h）。
 * 结果既写入 J-Link 可读的 g_m1_* 全局，也由 Input 任务用 m1_report_format /
 * m1_wtest_format 组装 "M1 ..." 与 "W ..." 两行经 USART1 输出。
 *
 * 约束（docs/17 P0/P1）：
 *   - M1 期间 U13/RC522 必须空座或隔离，否则 SPI1 事务会同时打到读卡器；
 *     24C02 只访问 0x50，不扫描 MPU6050(0x68)/WM8978(0x1A)。
 *   - 非 M1_SELFTEST 构建不执行任何探测/写入（默认诊断基线 HEX 行为不变）。
 *   - 24C02 写测依赖掉电前完成还原：原始 16 B 保存在 RAM，写测中途断电需重跑还原；
 *     自检把 16 B 写周期（5 ms/页）与还原放在同一次 run 内连续完成。
 */
#include "m1_selftest.h"

#ifdef M1_SELFTEST
#include <string.h>

#include "at24c02.h"
#include "bsp_i2c1.h"
#include "bsp_rtc.h"
#include "bsp_spi1.h"
#include "w25q128.h"
#endif

volatile uint32_t g_m1_selftest_done = 0u;
volatile int32_t g_m1_i2c_init_rc = 0;
volatile int32_t g_m1_eep_probe_rc = 0;
volatile int32_t g_m1_spi_init_rc = 0;
volatile int32_t g_m1_flash_jedec_rc = 0;
volatile uint32_t g_m1_w25q_jedec = 0u;
volatile int32_t g_m1_rtc_init_rc = 0;
volatile uint32_t g_m1_rtc_first_init = 0u;
volatile int32_t g_m1_rtc_read_rc = 0;
volatile uint32_t g_m1_rtc_boot_sec = 0u;
volatile uint32_t g_m1_rtc_now_sec = 0u;
volatile uint32_t g_m1_report_count = 0u;

volatile int32_t g_m1_eep_wr_rc = M1_WTEST_SKIP;
volatile int32_t g_m1_eep_restore_rc = M1_WTEST_SKIP;
volatile uint32_t g_m1_eep_orig_sum = 0u;
volatile int32_t g_m1_flash_wtest_state = M1_WTEST_SKIP;
volatile uint32_t g_m1_flash_sec_sum = 0u;

volatile int32_t g_m1_eepA_state = M1_EEPA_SKIP;
volatile uint32_t g_m1_eepA_sum = 0u;

void m1_selftest_fill(m1_report_t *out, uint32_t tick_ms)
{
    if (out == NULL)
    {
        return;
    }
    out->eep = g_m1_eep_probe_rc;
    out->jedec = g_m1_w25q_jedec;
    out->jrc = g_m1_flash_jedec_rc;
    out->lse = g_m1_rtc_init_rc;
    out->first = g_m1_rtc_first_init;
    out->rtc = g_m1_rtc_read_rc;
    out->sec = g_m1_rtc_now_sec;
    out->tick = tick_ms;
    out->n = g_m1_report_count;
}

/* ---- "W ..." 写测报告行格式化（纯 C，主机可测；不依赖 HAL/RTOS）---- */

#define M1_U32_DIGITS 10U
#define M1_I32_DIGITS 11U

#define M1W_FIELD_LEN(name, vdigits) ( 1U + (uint32_t)(sizeof(name) - 1U) + 1U + (uint32_t)(vdigits) )
#define M1W_WORST_CASE_LEN ( 1U /* "W" */ \
    + M1W_FIELD_LEN("eepw", M1_I32_DIGITS) \
    + M1W_FIELD_LEN("eepr", M1_I32_DIGITS) \
    + M1W_FIELD_LEN("eeps", M1_U32_DIGITS) \
    + M1W_FIELD_LEN("fst", M1_I32_DIGITS) \
    + M1W_FIELD_LEN("fsum", M1_U32_DIGITS) \
    + 2U /* "\r\n" */ \
    + 1U /* NUL */ )

typedef char m1_wtest_line_max_check[
    (M1_WTEST_LINE_MAX >= M1W_WORST_CASE_LEN) ? 1 : -1];

static size_t m1w_append_char(char *buf, size_t cap, size_t pos, char c)
{
    if ((buf != NULL) && ((pos + 1U) < cap))
    {
        buf[pos] = c;
    }
    return pos + 1U;
}

static size_t m1w_append_str(char *buf, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        pos = m1w_append_char(buf, cap, pos, *s);
        s++;
    }
    return pos;
}

static size_t m1w_append_u32(char *buf, size_t cap, size_t pos, uint32_t value)
{
    char digits[M1_U32_DIGITS];
    size_t n = 0U;

    if (value == 0U)
    {
        digits[n] = '0';
        n++;
    }
    else
    {
        while (value > 0U)
        {
            digits[n] = (char)('0' + (char)(value % 10U));
            n++;
            value /= 10U;
        }
    }
    while (n > 0U)
    {
        n--;
        pos = m1w_append_char(buf, cap, pos, digits[n]);
    }
    return pos;
}

static size_t m1w_append_i32(char *buf, size_t cap, size_t pos, int32_t value)
{
    uint32_t mag;

    if (value < 0)
    {
        pos = m1w_append_char(buf, cap, pos, '-');
        mag = (uint32_t)(-(value + 1)) + 1U;
    }
    else
    {
        mag = (uint32_t)value;
    }
    return m1w_append_u32(buf, cap, pos, mag);
}

#define M1W_APPEND_SPACE_NAME(name) \
    do \
    { \
        pos = m1w_append_char(buf, cap, pos, ' '); \
        pos = m1w_append_str(buf, cap, pos, #name "="); \
    } while (0)

void m1_wtest_fill(m1_wtest_t *out)
{
    if (out == NULL)
    {
        return;
    }
    out->eepw = g_m1_eep_wr_rc;
    out->eepr = g_m1_eep_restore_rc;
    out->eeps = g_m1_eep_orig_sum;
    out->fst = g_m1_flash_wtest_state;
    out->fsum = g_m1_flash_sec_sum;
}

size_t m1_wtest_format(char *buf, size_t cap, const m1_wtest_t *s)
{
    size_t pos = 0U;

    if (s == NULL)
    {
        if ((buf != NULL) && (cap > 0U))
        {
            buf[0] = '\0';
        }
        return 0U;
    }

    pos = m1w_append_str(buf, cap, pos, "W");
    M1W_APPEND_SPACE_NAME(eepw);
    pos = m1w_append_i32(buf, cap, pos, s->eepw);
    M1W_APPEND_SPACE_NAME(eepr);
    pos = m1w_append_i32(buf, cap, pos, s->eepr);
    M1W_APPEND_SPACE_NAME(eeps);
    pos = m1w_append_u32(buf, cap, pos, s->eeps);
    M1W_APPEND_SPACE_NAME(fst);
    pos = m1w_append_i32(buf, cap, pos, s->fst);
    M1W_APPEND_SPACE_NAME(fsum);
    pos = m1w_append_u32(buf, cap, pos, s->fsum);
    pos = m1w_append_str(buf, cap, pos, "\r\n");

    if ((buf != NULL) && (cap > 0U))
    {
        buf[(pos < cap) ? pos : (cap - 1U)] = '\0';
    }
    return pos;
}

/* ---- "A ..." 路线 A 24C02 0x80..0xBF 核实行格式化（纯 C，主机可测）---- */
void m1_eepa_fill(m1_eepa_t *out)
{
    if (out == NULL)
    {
        return;
    }
    out->state = g_m1_eepA_state;
    out->sum = g_m1_eepA_sum;
}

size_t m1_eepa_format(char *buf, size_t cap, const m1_eepa_t *s)
{
    size_t pos = 0U;

    if (s == NULL)
    {
        if ((buf != NULL) && (cap > 0U))
        {
            buf[0] = '\0';
        }
        return 0U;
    }
    pos = m1w_append_str(buf, cap, pos, "A");
    pos = m1w_append_char(buf, cap, pos, ' ');
    pos = m1w_append_str(buf, cap, pos, "eepA=");
    pos = m1w_append_i32(buf, cap, pos, s->state);
    pos = m1w_append_char(buf, cap, pos, ' ');
    pos = m1w_append_str(buf, cap, pos, "eepAs=");
    pos = m1w_append_u32(buf, cap, pos, s->sum);
    pos = m1w_append_str(buf, cap, pos, "\r\n");
    if ((buf != NULL) && (cap > 0U))
    {
        buf[(pos < cap) ? pos : (cap - 1U)] = '\0';
    }
    return pos;
}

#ifdef M1_SELFTEST

/* 16 B 测试图案：覆盖 0x00/0xFF 交替与多种位型；同时作为 W25Q128 末尾扇区“自测魔数”。 */
static const uint8_t s_test_pat[16] = {
    0xA5u, 0x5Au, 0x3Cu, 0xC3u, 0x0Fu, 0xF0u, 0x96u, 0x69u,
    0x12u, 0x34u, 0x56u, 0x78u, 0x9Au, 0xBCu, 0xDEu, 0xF1u
};

/* 静态缓冲：避免占用 Input 任务栈（384 words）。 */
static uint8_t s_eep_orig[AT24C02_CAPACITY_BYTES];
static uint8_t s_eep_rd[AT24C02_CAPACITY_BYTES];
static uint8_t s_fl_sec[W25Q128_SECTOR_SIZE];

/* 24C02 写路径：读原值 -> 跨页写+校验 -> 写回原值 -> 全片比对。 */
static void m1_eep_write_test(void)
{
    uint32_t sum = 0u;
    uint16_t i;
    int rc;

    if (g_m1_eep_probe_rc != 0)
    {
        return; /* 0x50 未应答：保持 M1_WTEST_SKIP */
    }
    rc = at24c02_read(bsp_i2c1_bus(), bsp_i2c1_ctx(), 0u, s_eep_orig, AT24C02_CAPACITY_BYTES);
    if (rc != 0)
    {
        g_m1_eep_wr_rc = (int32_t)rc;
        return;
    }
    for (i = 0u; i < AT24C02_CAPACITY_BYTES; i++)
    {
        sum += (uint32_t)s_eep_orig[i];
    }
    g_m1_eep_orig_sum = sum & 0xFFFFu;

    /* 0x10 起 16 B 跨 8 B 页边界（0x10-0x17 与 0x18-0x1F 两页）：页拆分写 + 读回校验。 */
    rc = at24c02_write_verify(bsp_i2c1_bus(), bsp_i2c1_ctx(), 0x10u, s_test_pat, 16u);
    g_m1_eep_wr_rc = (int32_t)rc;

    /* 写回原值，再读全片与原值快照逐字节比对。 */
    rc = at24c02_write(bsp_i2c1_bus(), bsp_i2c1_ctx(), 0x10u, &s_eep_orig[0x10], 16u);
    if (rc == 0)
    {
        rc = at24c02_read(bsp_i2c1_bus(), bsp_i2c1_ctx(), 0u, s_eep_rd, AT24C02_CAPACITY_BYTES);
    }
    if (rc == 0)
    {
        if (memcmp(s_eep_orig, s_eep_rd, AT24C02_CAPACITY_BYTES) != 0)
        {
            rc = M1_WTEST_MISMATCH;
        }
    }
    g_m1_eep_restore_rc = (int32_t)rc;
}

/* ---- 路线 A：24C02 0x80..0xBF 读写 + 断电保持核实（仅 M1_SELFTEST 构建）---- */
#define M1_EEPA_ADDR 0x80u
#define M1_EEPA_LEN  64u

/* 0x80..0xBF 专属魔数图案（首字节 0xA5 != 网关记录魔数 0x57）。 */
static uint8_t m1_eepa_pat(size_t i)
{
    return (uint8_t)(0xA5u ^ (uint8_t)(i * 7u));
}

/* 静态缓冲：避免占用 Input 任务栈。 */
static uint8_t s_eepA_rd[M1_EEPA_LEN];
static uint8_t s_eepA_wr[M1_EEPA_LEN];

static void m1_eepa_test(void)
{
    uint32_t sum = 0u;
    size_t i;
    int blank = 1;
    int magic = 1;
    int rc;

    if (g_m1_eep_probe_rc != 0)
    {
        return; /* 0x50 未应答：保持 M1_EEPA_SKIP */
    }
    rc = at24c02_read(bsp_i2c1_bus(), bsp_i2c1_ctx(), M1_EEPA_ADDR, s_eepA_rd, M1_EEPA_LEN);
    if (rc != 0)
    {
        g_m1_eepA_state = (int32_t)rc;
        return;
    }
    for (i = 0u; i < M1_EEPA_LEN; i++)
    {
        sum += (uint32_t)s_eepA_rd[i];
        if (s_eepA_rd[i] != 0xFFu) { blank = 0; }
        if (s_eepA_rd[i] != m1_eepa_pat(i)) { magic = 0; }
    }
    g_m1_eepA_sum = sum & 0xFFFFu;

    if (magic != 0)
    {
        /* 上次写入的魔数保留（跨断电重启）→ 断电保持成功，清除为 0xFF 还原。 */
        for (i = 0u; i < M1_EEPA_LEN; i++) { s_eepA_wr[i] = 0xFFu; }
        rc = at24c02_write_verify(bsp_i2c1_bus(), bsp_i2c1_ctx(), M1_EEPA_ADDR, s_eepA_wr, M1_EEPA_LEN);
        g_m1_eepA_state = (rc == 0) ? (int32_t)M1_EEPA_PERSIST_OK : (int32_t)rc;
        return;
    }
    if (blank != 0)
    {
        /* 首次（空区）：写魔数 + 读回校验，保留等待整板断电。 */
        for (i = 0u; i < M1_EEPA_LEN; i++) { s_eepA_wr[i] = m1_eepa_pat(i); }
        rc = at24c02_write_verify(bsp_i2c1_bus(), bsp_i2c1_ctx(), M1_EEPA_ADDR, s_eepA_wr, M1_EEPA_LEN);
        g_m1_eepA_state = (rc == 0) ? (int32_t)M1_EEPA_WRITTEN : (int32_t)rc;
        return;
    }
    /* 非空且非本魔数（已有真实网关记录/其它数据）：只读跳过，绝不擦写。 */
    g_m1_eepA_state = M1_EEPA_SKIP;
}

/* W25Q128 写路径：只操作末尾 4 KiB 扇区；非空且非自测数据时只读跳过。 */
static void m1_flash_write_test(void)
{
    const uint32_t base = M1_FLASH_TEST_SECTOR_ADDR;
    uint32_t sum = 0u;
    uint16_t i;
    int blank = 1;
    int rc;

    if ((g_m1_flash_jedec_rc != 0) || (g_m1_w25q_jedec != W25Q128_JEDEC_EXPECT))
    {
        return; /* 器件/ID 未就绪：保持 M1_WTEST_SKIP */
    }
    rc = w25q128_read(bsp_spi1_bus(), bsp_spi1_ctx(), base, s_fl_sec, W25Q128_SECTOR_SIZE);
    if (rc != 0)
    {
        g_m1_flash_wtest_state = (int32_t)rc;
        return;
    }
    for (i = 0u; i < W25Q128_SECTOR_SIZE; i++)
    {
        sum += (uint32_t)s_fl_sec[i];
        if (s_fl_sec[i] != 0xFFu)
        {
            blank = 0;
        }
    }
    g_m1_flash_sec_sum = sum & 0xFFFFu;

    if (blank != 0)
    {
        /* 首次（全空）：扇区首 16 B 页编程 + 跨 256 B 页边界两段（0xF8 与 0x100 各 8 B）。 */
        rc = w25q128_page_program(bsp_spi1_bus(), bsp_spi1_ctx(), base, s_test_pat, 16u);
        if (rc == 0)
        {
            rc = w25q128_page_program(bsp_spi1_bus(), bsp_spi1_ctx(), base + 0xF8u, s_test_pat, 8u);
        }
        if (rc == 0)
        {
            rc = w25q128_page_program(bsp_spi1_bus(), bsp_spi1_ctx(), base + 0x100u, &s_test_pat[8], 8u);
        }
        if (rc == 0)
        {
            rc = w25q128_verify(bsp_spi1_bus(), bsp_spi1_ctx(), base, s_test_pat, 16u);
        }
        if (rc == 0)
        {
            rc = w25q128_verify(bsp_spi1_bus(), bsp_spi1_ctx(), base + 0xF8u, s_test_pat, 16u);
        }
        g_m1_flash_wtest_state = (rc == 0) ? M1_FST_WRITTEN : (int32_t)rc;
        return;
    }

    if ((memcmp(&s_fl_sec[0], s_test_pat, 16u) == 0) &&
        (memcmp(&s_fl_sec[0xF8], s_test_pat, 16u) == 0))
    {
        /* 上次自测写入的数据保留（跨断电/复位）：擦除还原并全扇区校验为 0xFF。 */
        rc = w25q128_erase_sector(bsp_spi1_bus(), bsp_spi1_ctx(), base);
        if (rc == 0)
        {
            rc = w25q128_read(bsp_spi1_bus(), bsp_spi1_ctx(), base, s_fl_sec, W25Q128_SECTOR_SIZE);
        }
        if (rc == 0)
        {
            for (i = 0u; i < W25Q128_SECTOR_SIZE; i++)
            {
                if (s_fl_sec[i] != 0xFFu)
                {
                    rc = M1_WTEST_MISMATCH;
                    break;
                }
            }
        }
        g_m1_flash_wtest_state = (rc == 0) ? M1_FST_PERSIST_ERASED : (int32_t)rc;
        return;
    }

    /* 非空且无自测魔数：保留原值，不做任何擦写。 */
    g_m1_flash_wtest_state = M1_FST_SKIP;
}

void m1_selftest_run(void)
{
    int rc;
    uint8_t id[3] = { 0u, 0u, 0u };
    uint32_t sec = 0u;

    if (g_m1_selftest_done != 0u)
    {
        return;
    }

    /* 1) 24C02：I2C1 100 kHz，只访问 0x50（探测 + 写路径板测与还原）。 */
    rc = bsp_i2c1_init();
    g_m1_i2c_init_rc = (int32_t)rc;
    if (rc == 0)
    {
        rc = at24c02_probe(bsp_i2c1_bus(), bsp_i2c1_ctx());
    }
    g_m1_eep_probe_rc = (int32_t)rc;
    if (rc == 0)
    {
        m1_eep_write_test();
        m1_eepa_test();   /* 路线 A：0x80..0xBF 写读 + 断电保持核实 */
    }

    /* 2) W25Q128：SPI1 模式 0 / 2.625 MHz，片选只动 PB14（JEDEC + 末尾扇区写路径）。 */
    rc = bsp_spi1_init();
    g_m1_spi_init_rc = (int32_t)rc;
    if (rc == 0)
    {
        rc = w25q128_read_jedec(bsp_spi1_bus(), bsp_spi1_ctx(), id);
    }
    g_m1_flash_jedec_rc = (int32_t)rc;
    g_m1_w25q_jedec = ((uint32_t)id[0] << 16) | ((uint32_t)id[1] << 8) | (uint32_t)id[2];
    if (rc == 0)
    {
        m1_flash_write_test();
    }

    /* 3) LSE 32.768 kHz + RTC 1 Hz；首次上电写测量基准并置后备域标记。 */
    rc = bsp_rtc_init();
    g_m1_rtc_init_rc = (int32_t)rc;
    g_m1_rtc_first_init = g_bsp_rtc_first_init;
    if (rc == 0)
    {
        rc = bsp_rtc_get_unix(&sec);
        if (rc == 0)
        {
            g_m1_rtc_boot_sec = sec;
            g_m1_rtc_now_sec = sec;
        }
    }
    g_m1_rtc_read_rc = (int32_t)rc;
    g_m1_selftest_done = 1u;
}

void m1_selftest_sample(void)
{
    uint32_t sec = 0u;
    int rc;

    if (g_m1_selftest_done == 0u)
    {
        return;
    }
    if (g_m1_rtc_init_rc == 0)
    {
        rc = bsp_rtc_get_unix(&sec);
        g_m1_rtc_read_rc = (int32_t)rc;
        if (rc == 0)
        {
            g_m1_rtc_now_sec = sec;
        }
    }
}

#endif /* M1_SELFTEST */
