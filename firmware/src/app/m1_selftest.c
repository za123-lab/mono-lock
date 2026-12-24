/*
 * M1 板载存储/时钟自检（仅 -ExtraDefines M1_SELFTEST 测试构建调用）。
 *
 * 依次执行：24C02 探测 0x50（只探测不写）、W25Q128 读 JEDEC ID（只读不擦写）、
 * LSE/RTC 初始化与读秒（后备域首次写测量基准，见 bsp_rtc.h）。
 * 结果既写入 J-Link 可读的 g_m1_* 全局，也由 Input 任务用 m1_report_format 组装
 * 一行 "M1 ..." 经 USART1 输出。
 *
 * 约束（docs/17 P0/P1）：
 *   - M1 期间 U13/RC522 必须空座或隔离，否则 SPI1 事务会同时打到读卡器；
 *     24C02 只访问 0x50，不扫描 MPU6050(0x68)/WM8978(0x1A)。
 *   - 非 M1_SELFTEST 构建不执行任何探测（默认诊断基线 HEX 行为不变）。
 */
#include "m1_selftest.h"

#ifdef M1_SELFTEST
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

#ifdef M1_SELFTEST

void m1_selftest_run(void)
{
    int rc;
    uint8_t id[3] = { 0u, 0u, 0u };
    uint32_t sec = 0u;

    if (g_m1_selftest_done != 0u)
    {
        return;
    }

    /* 1) 24C02：I2C1 100 kHz，只发 0x50 地址探测 ACK，不写任何单元。 */
    rc = bsp_i2c1_init();
    g_m1_i2c_init_rc = (int32_t)rc;
    if (rc == 0)
    {
        rc = at24c02_probe(bsp_i2c1_bus(), bsp_i2c1_ctx());
    }
    g_m1_eep_probe_rc = (int32_t)rc;

    /* 2) W25Q128：SPI1 模式 0 / 2.625 MHz，片选只动 PB14，只读 JEDEC ID。 */
    rc = bsp_spi1_init();
    g_m1_spi_init_rc = (int32_t)rc;
    if (rc == 0)
    {
        rc = w25q128_read_jedec(bsp_spi1_bus(), bsp_spi1_ctx(), id);
    }
    g_m1_flash_jedec_rc = (int32_t)rc;
    g_m1_w25q_jedec = ((uint32_t)id[0] << 16) | ((uint32_t)id[1] << 8) | (uint32_t)id[2];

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
