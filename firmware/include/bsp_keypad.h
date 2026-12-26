/*
 * 4x4 薄膜矩阵键盘 BSP（GEC-M4 / STM32F407ZET6）。
 *
 * 依据 docs/03 §键盘、docs/19 §A：
 *   行 R1..R4 = PB6、PE5、PG15、PA6（开漏输出 + 上拉，空闲释放高，扫描时仅当前行拉低）
 *   （R3=PG15/P8-7，2026-12-26 由 PE6/P8-15 迁入；P8-15 留空）
 *   列 C1..C4 = PC7、PC8、PC9、PC11（输入 + 上拉）
 * 注意：
 *   - 这 8 个引脚在 docs/03 仍为「草案待核」，本 BSP 只在验证构建（-ExtraDefines M2_KEYPAD）
 *     被调用；默认构建不引用、不配置任何引脚。
 *   - PC8/PC9/PC11 与 microSD D0/D1/D3 共网（板上 100 kΩ 外部上拉），SD 卡槽必须空置、
 *     不得初始化 SDIO；PC7 不得配置为 USART6_RX；PB6 不得映射 USART1/I²C1；PA6 不得映射 SPI1。
 *   - 扫描不并行推挽驱动：任意时刻最多一行拉低，其余行高阻（释放）。
 */
#ifndef BSP_KEYPAD_H
#define BSP_KEYPAD_H

#include <stdint.h>

/* 配置 4 行（开漏输出，初始释放高）与 4 列（上拉输入）。 */
void bsp_keypad_init(void);

/*
 * 逐行扫描一次，返回 16 位触点掩码：bit = row*4 + col（row 0=R1..3=R4，col 0=C1..3=C4），
 * 1 表示该交点导通（键按下）。每行拉低后等待约 50 us 再读列，释放后等待约 20 us；
 * 整次扫描约 0.3 ms。调用方负责去抖（keypad_matrix 连续 3 帧）。
 */
uint16_t bsp_keypad_scan(void);

#endif /* BSP_KEYPAD_H */
