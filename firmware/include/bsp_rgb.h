/*
 * M2 RGB 三色 BSP（GEC-M4 / STM32F407ZET6）。
 *
 * 依据 docs/03 §2、docs/19 §F：R=PF11(TFTLCD-30)、G=PB1(TFTLCD-31)、B=PB0(TFTLCD-34)，共地=TFTLCD-26。
 * 注意：
 *   - 这三个引脚在 docs/03 仍为「草案待核」，本 BSP 只在验证构建（-ExtraDefines M2_RGB）
 *     被 m2_rgb_loop 调用；默认构建不引用、不配置。
 *   - 极性：共阳、active-low（0=亮，1=灭），参考「9组电子锁」RGB 用法。
 *   - 安全：限流须核实。仅适用于带板载限流的 RGB 模块；若为裸 LED，必须每色先串限流电阻，
 *     未确认限流/GPIO 电流预算前不得直驱。
 */
#ifndef BSP_RGB_H
#define BSP_RGB_H

#include <stdint.h>

/* 配置 PF11/PB1/PB0 为推挽输出，初始全灭（active-low 灭=高）。 */
void bsp_rgb_init(void);

/* bits: bit0=R, bit1=G, bit2=B，1=该色亮（逻辑），内部按 active-low 转物理电平。 */
void bsp_rgb_show_bits(uint8_t bits);

#endif /* BSP_RGB_H */
