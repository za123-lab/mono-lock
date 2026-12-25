#ifndef SIM_BSP_HALL_H
#define SIM_BSP_HALL_H

/*
 * SIM-1 主机替身：bsp_hall.h
 * 真实板端读 PB7 数字电平；主机侧返回注入电平（0/1）。
 * near/closed 的映射由模拟器配置（near_level=0 视为关门），hall_sensor 负责去抖与门态裁决。
 */
#include <stdint.h>

void bsp_hall_init(void);
uint8_t bsp_hall_read(void);

#endif /* SIM_BSP_HALL_H */
