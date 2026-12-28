/*
 * M1 自检（板载 24C02 / W25Q128 / RTC-LSE）对外接口与观测全局。
 * 注意：这些宏只在 -ExtraDefines M1_SELFTEST 构建下被调用；默认构建只链接空壳与格式化函数。
 */
#ifndef M1_SELFTEST_H
#define M1_SELFTEST_H

#include <stdint.h>

#include "m1_report.h"
#include "w25q128.h"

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

/* ---- M1 写路径板测（仅 M1_SELFTEST 构建；docs/17 P1-2 的写读/还原/掉电恢复）----
 * 24C02：读全片 256 B 到 RAM -> 在 0x10 起跨 8 B 页写 16 B 图案 -> 读回校验 ->
 *         写回原值 -> 全片读回与原始快照逐字节比对。
 * W25Q128：只动末尾 4 KiB 扇区（0xFFF000），要求该扇区为全 0xFF 才允许写测：
 *         首启（全空）：页编程测试图案（含跨页两段）并读回校验，保留数据等待整板断电；
 *         再次启动（发现魔数且内容匹配）：判定掉电/复位后数据保留，随后擦除并全扇区
 *         读回校验为 0xFF（还原）；非空且无魔数：只读跳过，绝不擦写未知数据。
 * 结果码：0 或状态值见 M1_FST_*；跳过/不一致见 M1_WTEST_*；其余负值为驱动错误码。
 */
#define M1_WTEST_SKIP      (-1001) /* 前置条件不满足（器件未就绪/扇区非空），未执行写测 */
#define M1_WTEST_MISMATCH  (-1002) /* 读回比对不一致 */
#define M1_FST_SKIP        0       /* W25Q128 末尾扇区非空且无测试魔数：只读跳过 */
#define M1_FST_WRITTEN     1       /* 本次已写入并读回校验，等待断电/复位复测保留 */
#define M1_FST_PERSIST_ERASED 2    /* 复测：魔数匹配（数据保留）且已擦除还原为全 0xFF */

/* 末尾 4 KiB 测试扇区基址（W25Q128 最后扇区）。 */
#define M1_FLASH_TEST_SECTOR_ADDR (W25Q128_CAPACITY_BYTES - W25Q128_SECTOR_SIZE)

extern volatile int32_t g_m1_eep_wr_rc;        /* 24C02 跨页写+读回校验返回码 */
extern volatile int32_t g_m1_eep_restore_rc;   /* 24C02 写回原值+全片比对返回码 */
extern volatile uint32_t g_m1_eep_orig_sum;    /* 24C02 原 256 B 字节和（低 16 位，留存原值摘要） */
extern volatile int32_t g_m1_flash_wtest_state;/* W25Q128 写测状态（M1_FST_* 或负值） */
extern volatile uint32_t g_m1_flash_sec_sum;   /* W25Q128 末尾扇区启动时读到的字节和（低 16 位） */

/* 写测报告行结构（"W ..." 与 "M1 ..." 分开输出，不改 M1 行格式）。 */
#define M1_WTEST_LINE_MAX 96U
typedef struct
{
    int32_t eepw;   /* 24C02 写+校验 */
    int32_t eepr;   /* 24C02 还原+比对 */
    uint32_t eeps;  /* 24C02 原值字节和 */
    int32_t fst;    /* W25Q128 写测状态 */
    uint32_t fsum;  /* W25Q128 末尾扇区字节和 */
} m1_wtest_t;

/* 把当前写测观测快照填入结构 / 组装一行 "W ...\r\n"（约定同 m1_report_format）。 */
void m1_wtest_fill(m1_wtest_t *out);
size_t m1_wtest_format(char *buf, size_t cap, const m1_wtest_t *s);

/* ---- 路线 A：24C02 0x80..0xBF（A/B 网关槽）读写 + 断电保持核实段（仅 M1_SELFTEST 构建）----
 * 进入时读 0x80..0xBF 共 64 B 原值：
 *   - 全 0xFF（空区）：写专属魔数图案→读回校验，保留不还原（等待整板断电）→ eepA=WRITTEN；
 *   - 已是本魔数（上次写入保留，断电重启后复测）：判定断电保持成功→写 0xFF 清除→ eepA=PERSIST_OK；
 *   - 非空且非本魔数（已有真实网关记录/其它数据）：只读跳过，绝不擦写 → eepA=SKIP。
 * 结果另由 h1_tasks 每 5 s 输出一行 "A eepA=<i32> eepAs=<u32>"（与 W 行、M1 行错开）。
 */
#define M1_EEPA_SKIP        0   /* 前置不满足（非空且非魔数），只读跳过，未写 */
#define M1_EEPA_WRITTEN     1   /* 已写入魔数并读回校验，等待断电重启复测 */
#define M1_EEPA_PERSIST_OK  2   /* 复测：魔数仍在（断电保持成功）且已清除为 0xFF */
#define M1_EEPA_LINE_MAX    64U

typedef struct
{
    int32_t  state;   /* M1_EEPA_* 或负的驱动错误码 */
    uint32_t sum;     /* 进入时 0x80..0xBF 64 B 原值字节和（低 16 位） */
} m1_eepa_t;

extern volatile int32_t  g_m1_eepA_state;   /* 0x80..0xBF 核实状态（M1_EEPA_* 或驱动错误码） */
extern volatile uint32_t g_m1_eepA_sum;     /* 进入时 0x80..0xBF 原值字节和（低 16 位） */

/* 把当前核实观测快照填入结构 / 组装一行 "A ...\r\n"（约定同 m1_report_format）。 */
void m1_eepa_fill(m1_eepa_t *out);
size_t m1_eepa_format(char *buf, size_t cap, const m1_eepa_t *s);

/* 把当前观测快照填入报告结构；tick_ms 由调用方传入（便于主机测试与解耦 HAL）。 */
void m1_selftest_fill(m1_report_t *out, uint32_t tick_ms);

#ifdef M1_SELFTEST
/* 一次性自检（任务上下文调用，内部含最长约 5 s 的 LSE 起振等待）；幂等。 */
void m1_selftest_run(void);
/* 刷新 RTC 当前秒并更新 g_m1_rtc_now_sec / g_m1_rtc_read_rc。 */
void m1_selftest_sample(void);
#endif

#endif /* M1_SELFTEST_H */
