/*
 * I2C1 BSP（HAL 驱动，PB8/PB9，100 kHz，只服务板载 24C02 @0x50）。
 *
 * 依据：docs/03-引脚分配表.md（I2C1 PB8/PB9，24C02 0x50 已核；MPU6050 0x68 预留、
 *       WM8978 0x1A 草案待核）；docs/11 §3（不得扫描其他地址；总线共享）。
 * 时钟/GPIO 在本 BSP 内初始化；HAL 只用阻塞式 API，超时均为毫秒值。
 * 不访问 MPU6050/WM8978，不改变它们的配置。
 */
#ifndef BSP_I2C1_H
#define BSP_I2C1_H

#include <stdint.h>

#include "at24c02.h"

/*
 * 单次 HAL I2C 存储读写超时。100 kHz 下 8 B 页写约 1 ms，但单次连续读可达 256 B
 * （约 256*9/100k ≈ 23 ms，见 at24c02_read 全片读与写测原值快照），故取 50 ms 覆盖
 * 最坏传输并留余量；超时仍为有界毫秒值，不使用 HAL_Delay/忙等。
 */
#define BSP_I2C1_TIMEOUT_MS 50u
/* 探测 0x50 的重试次数与每次地址等待超时；最坏约 TRIALS*TIMEOUT 毫秒。 */
#define BSP_I2C1_PROBE_TRIALS 2u
#define BSP_I2C1_PROBE_TIMEOUT_MS 5u

/*
 * 初始化 I2C1：PB8/PB9 复用 AF4 开漏 + 上拉，100 kHz 标准模式，7 位地址，
 * 无时钟拉伸。同时使能 DWT 周期计数器（仅调度器未启动时的写周期延时兜底）。
 * 幂等；0=成功，负值=参数/HAL 初始化失败（此时总线回调返回 AT24C02_ERR_BUS）。
 * 写路径（at24c02_write）每页后等待 tWR：调度器运行时用 vTaskDelay 让出 CPU，
 * 须在任务上下文调用（M1_SELFTEST 写测在 Input 任务内执行）。
 */
int bsp_i2c1_init(void);

/* 注入给 at24c02 驱动的总线实例与上下文；初始化前调用回调会返回错误。 */
const at24c02_bus_t *bsp_i2c1_bus(void);
void *bsp_i2c1_ctx(void);

/*
 * 诊断计数（J-Link 可直接读）：仅统计 24C02 总线回调中的失败，不改变返回码。
 * 用于区分“从机不应答”“线路超时”“HAL 其他错误”。
 */
extern volatile uint32_t g_bsp_i2c1_nack_count;
extern volatile uint32_t g_bsp_i2c1_timeout_count;
extern volatile uint32_t g_bsp_i2c1_err_count;

#endif /* BSP_I2C1_H */
