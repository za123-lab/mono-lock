/*
 * esp_stub/bsp_usart3.h —— 主机测试替身（放在正式 include 之前，仅供 test_m2_esp）。
 * 声明 m2_esp.c 用到的 USART3 DMA BSP 接口与诊断计数；实现见 test_m2_esp.c。
 */
#ifndef BSP_USART3_H
#define BSP_USART3_H

#include <stdint.h>

#define BSP_USART3_DEFAULT_BAUD 115200u

void bsp_usart3_init(uint32_t baud);
int bsp_usart3_set_baud(uint32_t baud);
int bsp_usart3_send(const uint8_t *data, uint32_t len, uint32_t wait_prev_ms);
int bsp_usart3_tx_busy(void);
uint32_t bsp_usart3_read(uint8_t *dst, uint32_t cap);
void bsp_usart3_service(void);
uint32_t bsp_usart3_get_baud(void);

extern volatile uint32_t g_esp_rx_bytes;
extern volatile uint32_t g_esp_rx_overflow;
extern volatile uint32_t g_esp_rx_errors;
extern volatile uint32_t g_esp_rx_ore;
extern volatile uint32_t g_esp_rx_fe;
extern volatile uint32_t g_esp_rx_ne;
extern volatile uint32_t g_esp_rx_pe;
extern volatile uint32_t g_esp_rx_recovery;
extern volatile uint32_t g_esp_rx_idle_cnt;
extern volatile uint32_t g_esp_tx_bytes;
extern volatile uint32_t g_esp_tx_done;
extern volatile uint32_t g_esp_tx_errors;

#endif /* BSP_USART3_H */