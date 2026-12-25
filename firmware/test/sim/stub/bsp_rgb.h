#ifndef SIM_BSP_RGB_H
#define SIM_BSP_RGB_H

/*
 * SIM-1 主机替身：bsp_rgb.h
 * 真实板端把逻辑颜色按 active-low 写 PF11/PB1/PB0；主机侧只记录逻辑位（bit0=R,bit1=G,bit2=B）。
 * 不替换 rgb_indicator 的状态→颜色与闪烁裁决。
 */
#include <stdint.h>

void bsp_rgb_init(void);
void bsp_rgb_show_bits(uint8_t bits);

#endif /* SIM_BSP_RGB_H */
