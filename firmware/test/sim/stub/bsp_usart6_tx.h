#ifndef SIM_BSP_USART6_TX_H
#define SIM_BSP_USART6_TX_H

/*
 * SIM-1 主机替身：bsp_usart6_tx.h
 * 真实板端经 USART6 单向发 GBK 字节给 TTS；主机侧不发声，只按固定提示目录反查并记录语音编号。
 */
#include <stdint.h>

void bsp_usart6_tx_init(void);
int bsp_usart6_tx_send(const uint8_t *data, uint32_t len);

#endif /* SIM_BSP_USART6_TX_H */
