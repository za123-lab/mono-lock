/*
 * esp_stub/h1_io.h —— 主机测试替身（放在正式 include 之前，仅供 test_m2_esp）。
 * 仅声明 m2_esp.c 用到的 USART1 控制台读/心跳发送接口，避免引入 FreeRTOS/HAL。
 */
#ifndef H1_IO_H
#define H1_IO_H

#include <stdint.h>

typedef enum
{
    BSP_UART1_TX_ACCEPTED = 0,
    BSP_UART1_TX_SKIPPED_BUSY = 1,
    BSP_UART1_TX_FAILED = 2
} bsp_uart1_tx_result_t;

bsp_uart1_tx_result_t bsp_uart1_send_heartbeat(const uint8_t *data, uint32_t len);
uint32_t bsp_uart1_read_rx(uint8_t *dst, uint32_t cap);

#endif /* H1_IO_H */