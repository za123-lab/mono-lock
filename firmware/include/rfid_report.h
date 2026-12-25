/*
 * RFID 验证报告行格式化（纯 C：无 HAL / RTOS / stdio / snprintf）。
 *
 * 输出一行 ASCII（字段间单空格）：
 *   R ver=<u32> present=<0|1> uid=<HEX|-> len=<0..10> ev=<0|1|2> age=<u32> n=<u32>\r\n
 * 字段含义：
 *   ver     = RC522 VersionReg 值（0x91/0x92 -> 145/146；0=未知/读失败）
 *   present = 当前是否在场（1/0，来自 rfid_card_state）
 *   uid     = 当前在场 UID 大写十六进制；无卡为 "-"
 *   len     = UID 字节数（0..10）
 *   ev      = 本帧事件（0=NONE,1=PRESENT,2=REMOVED）
 *   age     = 当前稳定态已持续毫秒
 *   n       = 报告序号（从 1 递增）
 * 本行只反映读卡器观测，不代表授权；识别结果只能交给裁决层（docs/17 §157）。
 */
#ifndef RFID_REPORT_H
#define RFID_REPORT_H

#include <stddef.h>
#include <stdint.h>

#define RFID_REPORT_LINE_MAX 112U

typedef struct
{
    uint32_t ver;
    uint8_t present;
    uint8_t uid[10];
    uint8_t uid_len;
    uint8_t ev;
    uint32_t age;
    uint32_t n;
} rfid_report_t;

/* 约定同 hall_report_format：返回所需长度（不含 NUL），截断仍返回完整长度；
 * cap>0 且 buf!=NULL 时始终 NUL 结尾；s==NULL 返回 0 并在允许时写空串。 */
size_t rfid_report_format(char *buf, size_t cap, const rfid_report_t *s);

#endif /* RFID_REPORT_H */
