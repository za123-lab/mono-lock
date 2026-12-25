/*
 * M2/VO1 TTS 透传验证（仅 -ExtraDefines M2_TTS 构建；默认构建不引用、不配置 PC6）。
 *
 * 作用：在 Input 任务每 10 ms 周期里，
 *   1) 从 USART1（板载 USB 调试口，COM）读取用户通过串口助手发来的字节；
 *   2) 以换行(\n)为一行结束；行内容分两类：
 *      - 纯数字 1..8：映射到固定提示目录对应 ID，播报该条 GBK 文案（避免中文编码问题）；
 *      - 其他：把该行原始 GBK 字节结构化校验后原样透传给 TTS（可自定义任意文案）。
 *   3) 经 USART6(PC6, 9600 8N1) 发出；发送后回一行 "TTS OK/BAD" 诊断。
 * 说明：单向发送，模块是否播完以试听为准；本构建只用于验证播报是否正确，不接入认证。
 */
#ifndef M2_TTS_H
#define M2_TTS_H

#include <stdint.h>

/* 由 Input 任务每 10 ms 调用一次（loopn 为 Input 任务循环计数，从 0 递增）。 */
void m2_tts_loop(uint32_t loopn, uint32_t now_ms);

/* J-Link / 诊断可观测全局。 */
extern volatile uint32_t g_m2_tts_init_done; /* 1=USART6 已初始化 */
extern volatile uint32_t g_m2_tts_lines;     /* 收到的完整行数 */
extern volatile uint32_t g_m2_tts_spoken;    /* 成功发出给 TTS 的次数 */
extern volatile uint32_t g_m2_tts_bad;       /* 非法（未知 ID/非法编码/发送失败）次数 */
extern volatile uint32_t g_m2_tts_last_id;   /* 最近一次提示号（原样透传记 0） */
extern volatile uint32_t g_m2_tts_last_len;  /* 最近一次发送字节数 */
extern volatile uint32_t g_m2_tts_last_rc;   /* 最近一次发送结果：1=成功 0=失败 */
extern volatile uint32_t g_m2_tts_overflow;  /* 超长行丢弃次数 */

#endif /* M2_TTS_H */
