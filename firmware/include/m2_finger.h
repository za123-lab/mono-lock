/*
 * M2/FW1 FPM10A 指纹验证构建（仅 -ExtraDefines M2_FINGER；默认构建不引用、不配置 PA2/PA3）。
 *
 * 作用：Input 任务每 10 ms 调用 m2_finger_loop()，用 USART1（板载 USB 调试口，115200）
 * 接收 ASCII 命令行，经 USART2(PA2/PA3, 57600 8N1) 与 FPM10A 交互，结果以单行 ASCII 回显。
 *
 * 命令（发送时以换行结束，自动忽略 \r）：
 *   help            打印命令列表
 *   info            读取系统参数（容量/安全等级/包大小/波特率设置），不发写命令
 *   list            读取指纹库索引表，列出已用 pageID 与数量
 *   match           两次采集链路：ReadSysPara → GenImg → Img2Tz(1) → Search(1,0,容量)
 *   enroll <page>   录入：GenImg+Img2Tz(1) → GenImg+Img2Tz(2) → RegModel → Store(page) → 索引复核
 *   delete <page>   删除单页：Delete(page,1) → 索引复核
 *   empty           清空指纹库：Empty → 索引复核
 *   cancel          发送 Cancel 取消当前指令
 *
 * 说明：
 *   - 仅验证用，不接入认证；page 由用户显式给出，代码不自动选页、不覆盖未知槽位。
 *   - GenImg 无手指/取图失败按 100 ms 间隔重发，单次采集总等待 8 s；其他命令单次超时 1.5 s，
 *     Store/Delete/Empty 等写命令超时 3 s。
 *   - 写命令（Store/Delete/Empty）超时后绝不重发，改为发送 ReadConList 核对索引：
 *     结果行带 WARN 标记（present=1 表示模块可能已写入但确认丢失，该页需隔离/人工核对）。
 *   - 空闲时收到的帧、重发间隙收到的迟到帧计入 g_m2_fp_late_frames 并丢弃；超时后重新发命令前
 *     清空 USART2 接收环形缓冲与解析器半帧，避免旧响应混入新命令（FPM10A 无请求序号，物理上无法
 *     完全区分极端迟到帧，只做保守清空与计数）。
 *   - 诊断行只含确认码/页号/分数/计数，不含指纹模板或原始帧。
 */
#ifndef M2_FINGER_H
#define M2_FINGER_H

#include <stdint.h>

void m2_finger_loop(uint32_t loopn, uint32_t now_ms);

/* J-Link / 诊断可观测全局。 */
extern volatile uint32_t g_m2_fp_init_done;   /* 1=USART2 已初始化 */
extern volatile uint32_t g_m2_fp_cmds;        /* 已接受命令数 */
extern volatile uint32_t g_m2_fp_ok;          /* 成功完成的命令数 */
extern volatile uint32_t g_m2_fp_fail;        /* 失败/警告结束的命令数 */
extern volatile uint32_t g_m2_fp_timeouts;    /* 命令步骤超时次数（含写超时后转核对） */
extern volatile uint32_t g_m2_fp_bad_frames;  /* 校验/长度错误或非 ACK 帧次数 */
extern volatile uint32_t g_m2_fp_late_frames; /* 空闲/重发间隙收到的迟到帧数 */
extern volatile uint32_t g_m2_fp_gen_retry;   /* GenImg 无手指/取图失败/无应答重发次数 */
extern volatile uint32_t g_m2_fp_tx_frames;   /* 发往模块的命令帧数 */
extern volatile uint32_t g_m2_fp_last_ack;    /* 最近一次应答确认码 */
extern volatile uint32_t g_m2_fp_last_page;   /* 最近一次 Search 命中页号 */
extern volatile uint32_t g_m2_fp_last_score;  /* 最近一次 Search 匹配分 */
extern volatile uint32_t g_m2_fp_capacity;    /* 最近一次读到的模块容量 */
extern volatile uint32_t g_m2_fp_used;        /* 最近一次索引表统计的已用数量 */

#endif /* M2_FINGER_H */
