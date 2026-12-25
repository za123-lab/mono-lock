/*
 * M2 RGB 验证报告行格式化（纯 C：无 HAL / RTOS / stdio / snprintf）。
 *
 * 输出一行 ASCII（字段间单空格）：
 *   RGB r=<0|1> g=<0|1> b=<0|1> n=<u32>\r\n
 * 字段含义：
 *   r/g/b = 当前逻辑颜色三通道（1=该色亮；物理电平由 bsp_rgb 按 active-low 转换）
 *   n     = 报告序号（从 1 递增）
 * 最坏长度约 31 字节（含 \r\n），RGB_REPORT_LINE_MAX=48 留余量并有编译期断言。
 */
#ifndef RGB_REPORT_H
#define RGB_REPORT_H

#include <stddef.h>
#include <stdint.h>

#define RGB_REPORT_LINE_MAX 48U

typedef struct
{
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint32_t n;
} rgb_report_t;

/* 约定同 keypad_report_format / hall_report_format。 */
size_t rgb_report_format(char *buf, size_t cap, const rgb_report_t *s);

#endif /* RGB_REPORT_H */
