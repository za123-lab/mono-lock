/*
 * M2 霍尔验证报告行格式化（纯 C：无 HAL / RTOS / stdio / snprintf）。
 *
 * 输出一行 ASCII（字段间单空格）：
 *   H raw=<0|1> near=<0|1> state=<0|1|2> age=<u32> ev=<0|1|2> n=<u32>\r\n
 * 字段含义：
 *   raw   = 本帧 bsp_hall_read() 归一化电平（0/1）
 *   near  = 配置的“靠近”电平（hall_sensor near_level，0/1），用于把 raw 映射成 state
 *   state = hall_sensor_state()（0=UNKNOWN,1=FAR,2=NEAR；UNKNOWN 不代表门关）
 *   age   = 当前稳定态已持续毫秒数（UNKNOWN 为 0）
 *   ev    = 本帧 hall_sensor_feed() 产生的事件（0=NONE,1=NEAR,2=FAR）
 *   n     = 报告序号（从 1 递增）
 * 最坏长度 57 字节（含 \r\n），HALL_REPORT_LINE_MAX=64 留余量并有编译期断言。
 * 说明：本行只反映数字电平与去抖状态，不代表锁舌位置或授权，不能据此放行。
 */
#ifndef HALL_REPORT_H
#define HALL_REPORT_H

#include <stddef.h>
#include <stdint.h>

#define HALL_REPORT_LINE_MAX 64U

typedef struct
{
    uint8_t raw;
    uint8_t near;
    uint8_t state;
    uint8_t ev;
    uint32_t age;
    uint32_t n;
} hall_report_t;

/* 约定同 keypad_report_format / m1_report_format：
 *   返回所需长度（不含 NUL），与 cap 无关；截断时仍返回完整长度；
 *   cap>0 且 buf!=NULL 时始终 NUL 结尾，绝不越界；s==NULL 返回 0 并在允许时写空串。 */
size_t hall_report_format(char *buf, size_t cap, const hall_report_t *s);

#endif /* HALL_REPORT_H */
