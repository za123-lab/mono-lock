/*
 * M2 霍尔验证（仅 -ExtraDefines M2_HALL 构建；默认构建不引用、不链接、不配置任何引脚）。
 *
 * 作用：在 Input 任务每 10 ms 周期里完成
 *   bsp_hall_read() → hall_sensor_feed()
 * 并把电平/状态/事件通过 USART1 心跳发送通道输出为 "H ..." 行（格式见 hall_report.h）。
 * 事件行在电平变化、状态变化或 hall_sensor 事件发生时立即排队发送（若发送缓冲在途则下一
 * 周期重试，最长保留 200 ms）；另有每 1 s（loopn%100==50，与心跳错开 500 ms）一次的周期
 * 状态行。near_level 默认按“靠近=低电平”配置，极性待实板磁铁实测确认后再定。
 */
#ifndef M2_HALL_H
#define M2_HALL_H

#include <stdint.h>

/* 由 Input 任务每 10 ms 调用一次（loopn 为 Input 任务循环计数，从 0 递增）。 */
void m2_hall_loop(uint32_t loopn, uint32_t now_ms);

/* J-Link / map 可观测全局（验证读数用）。 */
extern volatile uint32_t g_m2_hall_init_done;    /* 1=bsp_hall_init 已执行 */
extern volatile uint32_t g_m2_hall_raw;          /* 最近一次采样归一化电平（0/1） */
extern volatile uint32_t g_m2_hall_state;        /* hall_sensor_state() 值 */
extern volatile uint32_t g_m2_hall_age;          /* 当前稳定态持续毫秒数 */
extern volatile uint32_t g_m2_hall_event_last;   /* 最近一次 hall_sensor 事件码 */
extern volatile uint32_t g_m2_hall_event_count;  /* 累计非 NONE 事件数 */
extern volatile uint32_t g_m2_hall_report_count; /* 累计成功排队的 H 行数 */
extern volatile uint32_t g_m2_hall_tx_skip;      /* 发送通道在途跳过次数 */

#endif /* M2_HALL_H */
