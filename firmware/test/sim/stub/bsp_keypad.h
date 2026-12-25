#ifndef SIM_BSP_KEYPAD_H
#define SIM_BSP_KEYPAD_H

/*
 * SIM-1 主机替身：bsp_keypad.h
 * 真实 BSP 逐行扫描 4x4 矩阵；主机侧改为返回模拟器注入的 16 位触点掩码，
 * 再由真实 keypad_matrix 做消抖与鬼键裁决（不替换其裁决）。
 */
#include <stdint.h>

void bsp_keypad_init(void);
uint16_t bsp_keypad_scan(void);

#endif /* SIM_BSP_KEYPAD_H */
