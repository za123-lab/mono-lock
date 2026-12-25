/*
 * RC522 读卡器 BSP（仅 M2_RFID 验证构建）：PG7=NSS/SDA 片选、PG6=RST 复位；
 * 复用 bsp_spi1 已初始化的 SPI1 句柄做全双工传输（与 W25Q128 共用 SPI1）。
 *
 * 引脚依据：docs/03 §2（RC522 NSS/SDA=PG7、RST=PG6，草案待核；SCK/MISO/MOSI=PB3/PB4/PB5）。
 * 默认构建不配置 PG6/PG7、不含本文件；只在 -ExtraDefines M2_RFID 下参与编译。
 *
 * 极性：
 *   - 片选 PG7 低有效：选中拉低，空闲拉高（上电先置高再切输出，避免误选）。
 *   - 复位 PG6 按 MFRC522 NRSTPD 低有效（低复位、高工作）。若实测模块相反，翻转
 *     BSP_RFID_RST_ACTIVE_LOW 即可（仅影响 init 复位脉冲极性）。
 */
#ifndef BSP_RFID_H
#define BSP_RFID_H

#include <stdint.h>
#include "rc522.h"

/* 初始化 PG6/PG7 GPIO 并做一次上电复位脉冲；不含 RC522 软复位（由 rc522_init 完成）。 */
void bsp_rfid_init(void);

/* 供 rc522 驱动核注入的总线实例与上下文。 */
const rc522_bus_t *bsp_rfid_bus(void);
void *bsp_rfid_ctx(void);

/* 拉高片选，确保读卡器不选中（Bus 任务在切换设备前调用）。 */
void bsp_rfid_cs_deassert(void);

#endif /* BSP_RFID_H */
