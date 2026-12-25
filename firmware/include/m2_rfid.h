/*
 * M2 RFID（RC522）验证入口（仅 -ExtraDefines M2_RFID 构建；默认构建不引用、不配置 PG6/PG7）。
 *
 * 作用：在 Input 任务每 10 ms 周期里，按固定节奏通过 Bus 任务提交读卡事务：
 *   1) 每 100 ms 提交一次 BUS_OP_RFID_READ_UID，把结果喂 rfid_card 状态机；
 *      事件变化或每 1 s 周期输出一行 "R ..."（格式见 rfid_report.h）。
 *   2) 每 5 s 提交 BUS_OP_FLASH_JEDEC + BUS_OP_FLASH_READ（末尾扇区样本），与启动基线
 *      逐字节比对，验证读卡与 Flash 交替访问时 Flash 身份/样本不被破坏，输出 "RF FOK/FBAD"。
 * 识别结果只用于验证，不接入裁决层（docs/17 §157）。
 */
#ifndef M2_RFID_H
#define M2_RFID_H

#include <stdint.h>

void m2_rfid_loop(uint32_t loopn, uint32_t now_ms);

extern volatile uint32_t g_m2_rfid_init_done;
extern volatile uint32_t g_m2_rfid_version;     /* RC522 VersionReg（0=未识别） */
extern volatile uint32_t g_m2_rfid_present;     /* 当前是否在场（1/0） */
extern volatile uint32_t g_m2_rfid_ev_last;     /* 最近事件（0/1/2） */
extern volatile uint32_t g_m2_rfid_ev_count;    /* 累计非 NONE 事件数 */
extern volatile uint32_t g_m2_rfid_reads;       /* 成功读到 UID 次数 */
extern volatile uint32_t g_m2_rfid_no_card;     /* 无卡（超时）次数 */
extern volatile uint32_t g_m2_rfid_errors;      /* 其他读卡错误（BCC/冲突/总线）次数 */
extern volatile uint32_t g_m2_rfid_timeouts;    /* Bus 提交/完成超时次数 */
extern volatile uint32_t g_m2_rfid_rfid_rc;     /* 最近一次 rc522_read_uid 返回码（解释为 u32） */
extern volatile uint32_t g_m2_rfid_report_count;/* 累计成功排队的 R 行数 */
extern volatile uint32_t g_m2_rfid_tx_skip;     /* 发送通道在途跳过次数 */
extern volatile uint32_t g_m2_rfid_flash_jedec; /* 最近 Flash JEDEC（期望 0x00EF4018） */
extern volatile uint32_t g_m2_rfid_flash_ok;    /* Flash 复核通过次数 */
extern volatile uint32_t g_m2_rfid_flash_bad;   /* Flash 复核失败次数 */

#endif /* M2_RFID_H */
