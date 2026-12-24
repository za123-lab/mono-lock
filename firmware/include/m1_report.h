/*
 * M1 自检报告行格式化（纯 C：无 HAL / RTOS / stdio / snprintf，适配 Keil microlib）。
 *
 * 输出一行 ASCII（字段间单空格）：
 *   M1 eep=<i32> jedec=<6 位十六进制大写> jrc=<i32> lse=<i32> first=<u32>
 *      rtc=<i32> sec=<u32> tick=<u32> n=<u32>\r\n
 * 便于用现有串口采集脚本/串口助手直接读 24C02 应答、W25Q128 JEDEC、LSE/RTC 状态与走时。
 * 最坏长度 142 字节（含 \r\n），M1_REPORT_LINE_MAX=160 留余量并有编译期断言。
 */
#ifndef M1_REPORT_H
#define M1_REPORT_H

#include <stddef.h>
#include <stdint.h>

#define M1_REPORT_LINE_MAX 160U

typedef struct
{
    int32_t eep;      /* at24c02_probe 返回码：0=0x50 应答；负值见 at24c02_err_t */
    uint32_t jedec;   /* 实际读到的 24 位 JEDEC ID（0xEF4018 为 W25Q128JV） */
    int32_t jrc;      /* w25q128_read_jedec 返回码：0=一致，-8=ID 不符 */
    int32_t lse;      /* bsp_rtc_init 返回码：0=LSE/RTC 就绪；负值见 bsp_rtc.h */
    uint32_t first;   /* 1=后备域首次初始化（写入 2026-01-01 基准，非可信时间） */
    int32_t rtc;      /* bsp_rtc_get_unix 返回码：0=读到当前秒 */
    uint32_t sec;     /* 当前 UTC 秒（rtc != 0 时为 0） */
    uint32_t tick;    /* 采样时 HAL tick（ms） */
    uint32_t n;       /* 报告序号（从 1 递增） */
} m1_report_t;

/*
 * 与 fw_heartbeat_format 相同约定：
 *   - 返回所需长度（不含 NUL），与 cap 无关；截断时仍返回完整长度；
 *   - cap>0 且 buf!=NULL 时始终写 NUL 结尾，绝不越界；
 *   - s==NULL 返回 0，并在 buf/cap 允许时写空串。
 */
size_t m1_report_format(char *buf, size_t cap, const m1_report_t *s);

#endif /* M1_REPORT_H */
