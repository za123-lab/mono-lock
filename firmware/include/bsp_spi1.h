/*
 * SPI1 BSP（HAL 驱动，PB3/PB4/PB5 + 片选 PB14，只服务板载 W25Q128）。
 *
 * 依据：docs/03-引脚分配表.md（SPI1 SCK=PB3/MISO=PB4/MOSI=PB5，F_CS=PB14 已核；
 *       SPI1 与 NRF24L01、RC522 共用）；docs/11 §3（片选一次只选一个从设备）。
 * SPI 模式 0、8 位、MSB first、主模式、软件 NSS；本 BSP 只操作 Flash 的 CS(PB14)，
 * 不配置/不选中 NRF24L01 与 RC522。SPI1 的共享仲裁由更高层 Bus 任务负责。
 */
#ifndef BSP_SPI1_H
#define BSP_SPI1_H

#include <stdint.h>

#include "w25q128.h"

/* 单次 HAL SPI 全双工传输超时：最长一帧 256 B @2.625 MHz 约 0.8 ms，100 ms 足够。 */
#define BSP_SPI1_TIMEOUT_MS 100u
/* PCLK2=84 MHz 时 SPI1 分频 /32 -> 2.625 MHz（W25Q128 读时钟上限 50 MHz 内的保守值）。 */
#define BSP_SPI1_SCK_EXPECTED_HZ 2625000u

/*
 * 初始化 SPI1 与 Flash 片选 PB14（空闲高）。
 * PB3/PB4 从复位默认 JTAG (AF0) 改为 AF5 SPI1，释放 JTAG；PA13/PA14 (SWD) 不触碰。
 * 幂等；0=成功，负值=HAL 初始化失败（此时总线回调返回 W25Q128_ERR_BUS）。
 */
int bsp_spi1_init(void);

/* 注入给 w25q128 驱动的总线实例与上下文；初始化前调用回调会返回错误。 */
const w25q128_bus_t *bsp_spi1_bus(void);
void *bsp_spi1_ctx(void);

/* 诊断计数（J-Link 可读）：HAL 超时（可能短包）与其他错误分别统计。 */
extern volatile uint32_t g_bsp_spi1_short_count;
extern volatile uint32_t g_bsp_spi1_err_count;

#endif /* BSP_SPI1_H */
