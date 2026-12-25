/*
 * M2 霍尔门磁 BSP（GEC-M4 / STM32F407ZET6）。
 *
 * 依据 docs/03 §2、docs/19 §E：
 *   DOUT = PB7（输入 + 上拉）。AOUT 不接。
 * 注意：
 *   - PB7 在 docs/03 仍为「草案待核」，本 BSP 只在验证构建（-ExtraDefines M2_HALL）
 *     被 m2_hall_loop 调用；默认构建不引用、不配置该引脚。
 *   - PB7 不得映射 USART1 或 I²C1（docs/03 §3）。
 *   - 单根数字 DOUT 无法区分“断线/悬空”和某个稳定电平；本 BSP 只读电平，不做断线判断，
 *     也不把任何电平当作安全状态。
 *   - 极性（磁铁靠近时高/低）待实测确认；这里只返回原始归一化电平，由上层按 near_level 解释。
 */
#ifndef BSP_HALL_H
#define BSP_HALL_H

#include <stdint.h>

/* 配置 PB7 为输入 + 上拉（DOUT 数字量）。 */
void bsp_hall_init(void);

/* 读取 DOUT 数字电平：GPIO_PIN_SET -> 1，否则 0。 */
uint8_t bsp_hall_read(void);

#endif /* BSP_HALL_H */
