/*
 * ESP-01 / ESP8266 USART3 BSP（GEC-M4 / STM32F407ZET6）。
 *
 * 依据 docs/03 §1/§2、docs/11 §3、docs/14 §2.2、docs/19 §G：
 *   USART3_TX = PB10 → UART3 选择排针 3-5 → P7-7 → ESP-01 RXD
 *   USART3_RX = PB11 ← UART3 选择排针 4-6 ← P7-2 ← ESP-01 TXD
 *   P7-8 = VDD_WIFI（与 U13-2 RC522 共用 U14 SP6205，余量未核前禁止同时供电）。
 *
 * 硬件与隔离约束：
 *   - ESP-01 外接项在 docs/03 中目前为「草案待核」，本模块整体受 M2_ESP 宏保护：
 *     默认构建为空翻译单元，不配置 PB10/PB11，不定义 huart3，不影响默认 HEX。
 *   - RX：DMA1 Stream1 Ch4 循环接收（4096 B 常规 SRAM）+ USART3 IDLE / HT / TC 分段记账
 *     （复用 uart_rx_account），32 位单调生产/消费计数可精确检测整圈覆盖并计数。
 *   - TX：DMA1 Stream3 Ch4 单次发送（2048 B 常规 SRAM），发完在 TC 回调释放缓冲并清零已发区。
 *   - 中断优先级：USART3 / DMA1_Stream1 / DMA1_Stream3 统一抢占优先级 6（docs/14 §2.2），
 *     位于 5..14 允许调用 FreeRTOS FromISR API 区间。
 */
#ifndef BSP_USART3_H
#define BSP_USART3_H

#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"

#define BSP_USART3_DEFAULT_BAUD    115200u
#define BSP_USART3_RX_BUF_SIZE     4096u  /* 2 的幂；115200 8N1 满速可容忍 ~355 ms 未消费 */
#define BSP_USART3_TX_BUF_SIZE     2048u  /* 覆盖单次最大 AT+CIPSEND 负载（2048 B） */

/* 初始化 PB10/PB11 (AF7)、USART3 与 DMA1 Stream1/3；baud==0 时使用 115200。 */
void bsp_usart3_init(uint32_t baud);

/* 运行期切换波特率（安全中止 DMA 后重配并重启循环接收），返回 0 成功、-1 失败。 */
int bsp_usart3_set_baud(uint32_t baud);

/* 注册 RX/TX 完成时要通知的 FreeRTOS 任务句柄（NULL 表示不发通知，用于轮询控制台）。 */
void bsp_usart3_set_notify_task(TaskHandle_t task_handle);

/* 任务上下文服务函数：处理 ISR 标记的 RX 错误停收恢复（HAL_UART_Receive_DMA 重装）。 */
void bsp_usart3_service(void);

/*
 * 通过 DMA 发送数据：若上一帧仍在途且 wait_prev_ms > 0，则以 1 ms 退让等待其结束；
 * 随后拷入静态 DMA 缓冲并异步启动 DMA1 Stream3 传输。
 * 返回 0 成功启动，-2 忙/等待超时，-1 参数非法或 HAL 错误。
 */
int bsp_usart3_send(const uint8_t *data, uint32_t len, uint32_t wait_prev_ms);

/* 查询当前 TX DMA 是否在途（1=忙，0=空闲）。 */
int bsp_usart3_tx_busy(void);

/* 从 4096 B 循环 DMA 缓冲读取新增字节到 dst（最多 cap 字节），返回实际字节数。 */
uint32_t bsp_usart3_read(uint8_t *dst, uint32_t cap);

/* 返回 RX 流代次：覆盖/线路错/重装/改速时递增；读取前后核对可丢弃可疑块(S04)。 */
uint32_t bsp_usart3_get_rx_gen(void);

/* 丢弃当前未消费的 RX 字节（不停止 DMA）。 */
void bsp_usart3_flush_rx(void);

/* 返回当前配置的波特率。 */
uint32_t bsp_usart3_get_baud(void);

/* ---- 供 bsp_uart1.c 中 HAL_UART_*Callback 按实例分发的内部钩子 ---- */
struct __UART_HandleTypeDef;
void bsp_usart3_on_rx_half(struct __UART_HandleTypeDef *huart);
void bsp_usart3_on_rx_cplt(struct __UART_HandleTypeDef *huart);
void bsp_usart3_on_tx_cplt(struct __UART_HandleTypeDef *huart);
void bsp_usart3_on_abort_tx(struct __UART_HandleTypeDef *huart);
void bsp_usart3_on_abort_rx(struct __UART_HandleTypeDef *huart);
void bsp_usart3_on_error(struct __UART_HandleTypeDef *huart);

/* ---- 诊断与故障观测计数 ---- */
extern volatile uint32_t g_esp_rx_bytes;      /* 累计经 DMA+IDLE 记账接收的总字节数 */
extern volatile uint32_t g_esp_rx_overflow;   /* 循环环未及时消费被覆盖丢失的字节数 */
extern volatile uint32_t g_esp_rx_errors;     /* RX 线路/DMA 错误总次数 */
extern volatile uint32_t g_esp_rx_ore;        /* 硬件溢出 ORE 次数 */
extern volatile uint32_t g_esp_rx_fe;         /* 帧错误 FE 次数 */
extern volatile uint32_t g_esp_rx_ne;         /* 噪声错误 NE 次数 */
extern volatile uint32_t g_esp_rx_pe;         /* 校验错误 PE 次数 */
extern volatile uint32_t g_esp_rx_recovery;   /* 任务上下文 RX DMA 重装恢复次数 */
extern volatile uint32_t g_esp_rx_idle_cnt;   /* IDLE 中断触发次数 */
extern volatile uint32_t g_esp_tx_bytes;      /* 累计 TX DMA 启动发送的字节数 */
extern volatile uint32_t g_esp_tx_done;       /* TX TC 完成帧数 */
extern volatile uint32_t g_esp_tx_errors;     /* TX 启动失败或 DMA 错误次数 */

#endif /* BSP_USART3_H */
