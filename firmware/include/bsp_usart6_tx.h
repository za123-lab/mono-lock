/*
 * 中文 TTS 单向发送 BSP（GEC-M4 / STM32F407ZET6）。
 *
 * 依据 docs/03 §2、docs/19 §D：USART6 仅 TX，PC6 = USART6_TX（P8-8），9600 8N1。
 * 注意：
 *   - PC6 在 docs/03 仍为「草案待核」，本 BSP 只在验证构建（-ExtraDefines M2_TTS）
 *     被 m2_tts_loop 调用；默认构建不引用、不配置该引脚。
 *   - 只开 TX，不开 RX（PC7 留给键盘，TTS 模块 TX 黄线绝缘，无回传）。
 *   - PC6 与板载音频 MCLK 共网，本固件不初始化 I²S，故不冲突；但仍需实板核线确认。
 *   - 9600 8N1；8Ω 播报峰值约 320 mA，5 V 供电余量需实测（docs/03 §2）。
 */
#ifndef BSP_USART6_TX_H
#define BSP_USART6_TX_H

#include <stdint.h>

/* 配置 PC6 为 USART6_TX 推挽复用，USART6 只使能发送，9600 8N1。 */
void bsp_usart6_tx_init(void);

/*
 * 阻塞发送一段 GBK 字节给 TTS 模块（轮询 HAL_UART_Transmit）。
 * 成功返回 0；参数非法或 HAL 失败/超时返回 -1。
 * 方向单向：调用方无法得知模块是否播完，只能以试听为准。
 * 超时按帧长估算（9600 8N1 约 1.04 ms/字节 + 固定余量）。
 */
int bsp_usart6_tx_send(const uint8_t *data, uint32_t len);

#endif /* BSP_USART6_TX_H */
