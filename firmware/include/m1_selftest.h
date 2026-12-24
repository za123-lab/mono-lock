/*
 * M1 自检（板载 24C02 / W25Q128 / RTC-LSE）对外接口与观测全局。
 * 注意：这些宏只在 -ExtraDefines M1_SELFTEST 构建下被调用；默认构建只链接空壳与格式化函数。
 */
#ifndef M1_SELFTEST_H
#define M1_SELFTEST_H

#include <stdint.h>

#include "m1_report.h"

/* ---- J-Link 可读观测（定义在 m1_selftest.c）---- */
extern volatile uint32_t g_m1_selftest_done;   /* 1=一次性自检已执行 */
extern volatile int32_t g_m1_i2c_init_rc;      /* bsp_i2c1_init 返回码 */
extern volatile int32_t g_m1_eep_probe_rc;     /* at24c02_probe 返回码：0=0x50 ACK */
extern volatile int32_t g_m1_spi_init_rc;      /* bsp_spi1_init 返回码 */
extern volatile int32_t g_m1_flash_jedec_rc;   /* w25q128_read_jedec 返回码：0=EF4018 */
extern volatile uint32_t g_m1_w25q_jedec;      /* 实际 24 位 JEDEC ID */
extern volatile int32_t g_m1_rtc_init_rc;      /* bsp_rtc_init 返回码：0=LSE/RTC 就绪 */
extern volatile uint32_t g_m1_rtc_first_init;  /* 1=后备域首次初始化并写入基准 */
extern volatile int32_t g_m1_rtc_read_rc;      /* 最近一次 bsp_rtc_get_unix 返回码 */
extern volatile uint32_t g_m1_rtc_boot_sec;    /* 首次读到的 UTC 秒 */
extern volatile uint32_t g_m1_rtc_now_sec;     /* 最近一次读到的 UTC 秒 */
extern volatile uint32_t g_m1_report_count;    /* 已输出 M1 报告行数 */

/* 把当前观测快照填入报告结构；tick_ms 由调用方传入（便于主机测试与解耦 HAL）。 */
void m1_selftest_fill(m1_report_t *out, uint32_t tick_ms);

#ifdef M1_SELFTEST
/* 一次性自检（任务上下文调用，内部含最长约 5 s 的 LSE 起振等待）；幂等。 */
void m1_selftest_run(void);
/* 刷新 RTC 当前秒并更新 g_m1_rtc_now_sec / g_m1_rtc_read_rc。 */
void m1_selftest_sample(void);
#endif

#endif /* M1_SELFTEST_H */
