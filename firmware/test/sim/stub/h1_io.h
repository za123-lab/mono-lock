#ifndef SIM_H1_IO_H
#define SIM_H1_IO_H

/*
 * SIM-1 主机替身：h1_io.h
 * 只保留 lock_integ.c 需要的两个出口（串口心跳输出、蜂鸣器）。
 * 真实板端头文件包含 FreeRTOS/HAL，主机侧不能引入；本替身必须排在其前面。
 */
#include <stdint.h>

typedef enum
{
    BSP_UART1_TX_ACCEPTED = 0,
    BSP_UART1_TX_SKIPPED_BUSY = 1,
    BSP_UART1_TX_FAILED = 2
} bsp_uart1_tx_result_t;

/* 模拟串口：把一帧文本交给模拟器记账/回显，返回已接受。 */
bsp_uart1_tx_result_t bsp_uart1_send_heartbeat(const uint8_t *data, uint32_t len);

/* 模拟蜂鸣器输出电平（1=响，0=停）。 */
void bsp_beep_set(int on);

#endif /* SIM_H1_IO_H */
