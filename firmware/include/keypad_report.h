/*
 * M2 键盘验证报告行格式化（纯 C：无 HAL / RTOS / stdio / snprintf）。
 *
 * 输出一行 ASCII（字段间单空格）：
 *   K raw=<4 位十六进制大写> held=<2 位十六进制大写> ev=<2 位十六进制大写>
 *     key=<2 位十六进制大写> mode=<u> len=<u> n=<u32>\r\n
 * 字段含义：
 *   raw  = 本帧 bsp_keypad_scan() 原始触点掩码（bit = row*4 + col）
 *   held = keypad_matrix_held()（0xFE=无键，0xFF=多键/鬼键锁出，其余为键码）
 *   ev   = 本帧 key_input_tick 事件码（key_input_event_t，0=NONE）
 *   key  = 当前 held 键码（无键时为 FE）
 *   mode = 当前输入模式（key_input_mode_t）
 *   len  = 当前编辑缓冲位数（不输出任何 PIN 数字）
 *   n    = 报告序号（从 1 递增）
 * 最坏长度 63 字节（含 \r\n），KEYPAD_REPORT_LINE_MAX=80 留余量并有编译期断言。
 */
#ifndef KEYPAD_REPORT_H
#define KEYPAD_REPORT_H

#include <stddef.h>
#include <stdint.h>

#define KEYPAD_REPORT_LINE_MAX 80U

typedef struct
{
    uint16_t raw;
    uint8_t held;
    uint8_t ev;
    uint8_t key;
    uint8_t mode;
    uint8_t len;
    uint32_t n;
} keypad_report_t;

/* 约定同 fw_heartbeat_format / m1_report_format：
 *   返回所需长度（不含 NUL），与 cap 无关；截断时仍返回完整长度；
 *   cap>0 且 buf!=NULL 时始终 NUL 结尾，绝不越界；s==NULL 返回 0 并在允许时写空串。 */
size_t keypad_report_format(char *buf, size_t cap, const keypad_report_t *s);

#endif /* KEYPAD_REPORT_H */
