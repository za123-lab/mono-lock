/*
 * FPM10A 指纹模块 USART2 BSP（GEC-M4 / STM32F407ZET6）。
 *
 * 依据 docs/03 §2、docs/19 §B：
 *   USART2_TX = PA2 → P5-2 → 模块 RX（板发，模块收）
 *   USART2_RX = PA3 ← P5-3 ← 模块 TX（模块发，板收）
 *   57600 8N1（旧报告候选值，需 H1 核实模块手册/实物）。
 *
 * 注意：
 *   - PA2/PA3 在 docs/03 中仍为「草案待核」，本 BSP 只在验证构建（-ExtraDefines M2_FINGER）
 *     被 m2_finger.c 引用；默认构建整个文件为空翻译单元，不配置 PA2/PA3。
 *   - PA2 共以太网 MDIO、PA3 共 PWM_DAC 前端：本固件不初始化以太网/PWM 音频，仅把两脚配为 AF7。
 *   - P5-1 为 5 V 禁止接指纹；模块 3.3 V 取 P3-1、GND 取 P5-4（见 docs/03 §2/§3、docs/19 §B）。
 *   - 接收用 USART2 RXNE 中断逐字节入环形缓冲（ISR 只搬字节/计数，不解析、不调 FreeRTOS API）；
 *     发送用 HAL_UART_Transmit 短帧轮询（单帧最长约 20 字节，57600 下约 3.5 ms）。
 *   - USART2 中断优先级 8（docs/14 §2.2：5～14 可调用内核 API；本 ISR 不调用）。
 */
#ifndef BSP_USART2_H
#define BSP_USART2_H

#include <stdint.h>

/* 配置 PA2=USART2_TX、PA3=USART2_RX（AF7），57600 8N1，开启 RXNE 中断。 */
void bsp_usart2_init(void);

/* 短帧阻塞发送；成功返回 0，参数非法/HAL 失败返回 -1。 */
int bsp_usart2_send(const uint8_t *data, uint32_t len);

/* 从环形缓冲取出最多 cap 字节到 dst，返回实际字节数。 */
uint32_t bsp_usart2_read(uint8_t *dst, uint32_t cap);

/* 丢弃当前环形缓冲内未读字节（超时/重发前清残帧用）。 */
void bsp_usart2_flush_rx(void);

/* 诊断计数（ISR 写，uint32 对齐访问）。 */
extern volatile uint32_t g_fp_rx_bytes;     /* 累计收到的字节数 */
extern volatile uint32_t g_fp_rx_overflow;  /* 环形缓冲溢出丢弃字节数 */
extern volatile uint32_t g_fp_rx_errors;    /* 溢出/帧错/噪声/校验等线路错误次数 */

#endif /* BSP_USART2_H */
