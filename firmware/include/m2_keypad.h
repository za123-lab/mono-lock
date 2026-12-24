/*
 * M2 键盘验证（仅 -ExtraDefines M2_KEYPAD 构建；默认构建不引用、不链接、不配置任何引脚）。
 *
 * 作用：在 Input 任务每 10 ms 周期里完成
 *   bsp_keypad_scan() → keypad_matrix_feed() → key_input_tick()
 * 并把状态/事件通过 USART1 心跳发送通道输出为 "K ..." 行（格式见 keypad_report.h）。
 * 事件行在状态变化或 key_input 事件发生时立即排队发送（若发送缓冲在途则下一周期重试，
 * 最长保留 200 ms）；另有每 1 s（loopn%100==50，与心跳错开 500 ms）一次的周期状态行。
 * 不输出任何 PIN 数字；SUBMIT 时仅取走一次性槽并丢弃（验证用）。
 */
#ifndef M2_KEYPAD_H
#define M2_KEYPAD_H

#include <stdint.h>

/* 由 Input 任务每 10 ms 调用一次（loopn 为 Input 任务循环计数，从 0 递增）。 */
void m2_keypad_loop(uint32_t loopn, uint32_t now_ms);

/* J-Link / map 可观测全局（验证读数用）。 */
extern volatile uint32_t g_m2_kpad_init_done;    /* 1=bsp_keypad_init 已执行 */
extern volatile uint32_t g_m2_kpad_raw;          /* 最近一次扫描原始掩码 */
extern volatile uint32_t g_m2_kpad_held;         /* keypad_matrix_held() 值 */
extern volatile uint32_t g_m2_kpad_ev_last;      /* 最近一次 key_input 事件码 */
extern volatile uint32_t g_m2_kpad_mode;         /* 最近输入模式 */
extern volatile uint32_t g_m2_kpad_len;          /* 最近编辑缓冲位数 */
extern volatile uint32_t g_m2_kpad_ev_count;     /* 累计 key_input 非 NONE 事件数 */
extern volatile uint32_t g_m2_kpad_report_count; /* 累计成功排队的 K 行数 */
extern volatile uint32_t g_m2_kpad_submit_count; /* 累计 SUBMIT 事件次数 */
extern volatile uint32_t g_m2_kpad_tx_skip;      /* 发送通道在途跳过次数 */

#endif /* M2_KEYPAD_H */
