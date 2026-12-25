#ifndef H1_IO_H
#define H1_IO_H

/*
 * 主机测试专用 h1_io.h 替身（firmware/test/host/fp_stub/）。
 *
 * 仅声明 m2_finger.c 需要的 USART1 非阻塞发送接口与 RX 读取接口，避免把 FreeRTOS
 * 头文件拖进主机纯 C 测试。该目录在 run-native-tests.sh 中通过 -I 置于正式 include 之前。
 * 真实板级接口见 firmware/include/h1_io.h。
 */

#include <stdint.h>

typedef enum
{
    BSP_UART1_TX_ACCEPTED = 0,      /* 已拷入静态缓冲并启动 TX-DMA */
    BSP_UART1_TX_SKIPPED_BUSY = 1,  /* 上一帧在途：跳过，不覆盖 */
    BSP_UART1_TX_FAILED = 2         /* 参数/状态/HAL 失败：未启动 */
} bsp_uart1_tx_result_t;

/* 非阻塞发送一帧文本：data/len 由调用方保证在返回前有效。 */
bsp_uart1_tx_result_t bsp_uart1_send_heartbeat(const uint8_t *data, uint32_t len);

/* 读取 USART1 RX 收到的新增字节（保存回显/命令输入）。返回实际拷贝字节数。 */
uint32_t bsp_uart1_read_rx(uint8_t *dst, uint32_t cap);

#endif /* H1_IO_H */