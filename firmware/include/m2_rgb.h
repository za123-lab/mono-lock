/*
 * M2 RGB 验证（仅 -ExtraDefines M2_RGB 构建；默认构建不引用、不链接、不配置任何引脚）。
 *
 * 作用：在 Input 任务每 10 ms 周期里，每 1 s 切换一种颜色，按 红→绿→蓝→黄→青→紫→白→灭
 * 循环，调用 bsp_rgb_show_bits() 驱动 PF11/PB1/PB0（共阳 active-low），并把当前颜色经 USART1
 * 心跳发送通道输出为 "RGB ..." 行（格式见 rgb_report.h）。
 * 说明：本验证仅证明三路 GPIO 输出与极性；限流须核实，异常退回板载双红灯。
 */
#ifndef M2_RGB_H
#define M2_RGB_H

#include <stdint.h>

/* 由 Input 任务每 10 ms 调用一次（loopn 为 Input 任务循环计数，从 0 递增）。 */
void m2_rgb_loop(uint32_t loopn, uint32_t now_ms);

/* J-Link / map 可观测全局（验证读数用）。 */
extern volatile uint32_t g_m2_rgb_init_done;    /* 1=bsp_rgb_init 已执行 */
extern volatile uint32_t g_m2_rgb_bits;         /* 当前逻辑颜色掩码 bit0=R/1=G/2=B */
extern volatile uint32_t g_m2_rgb_step;         /* 当前序列步号 */
extern volatile uint32_t g_m2_rgb_report_count; /* 累计成功排队的 RGB 行数 */
extern volatile uint32_t g_m2_rgb_tx_skip;      /* 发送通道在途跳过次数 */

#endif /* M2_RGB_H */
