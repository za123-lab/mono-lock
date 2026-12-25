#ifndef LOCK_CRED_H
#define LOCK_CRED_H

#include <stdint.h>

/*
 * 本地凭据比对（纯 C，无 HAL / RTOS / 动态分配，主机可直接单测）。
 *
 * P0 离线整机集成阶段：用户密码 PIN 与已登记 RFID 卡用固件内静态默认值比对，
 * 用于区分「正确凭据」与「错误凭据」。指纹以「库内搜索命中」为合法凭据（由 fp_auth 负责）。
 *
 * 修改 / 批量维护见 lock_cred.c 顶部注释；本模块不含任何明文日志或回显。
 */

#define LOCK_PIN_LEN 6u          /* PIN 六位 ASCII 数字（docs/04 §31） */
#define LOCK_CARD_UID_LEN 4u     /* 本项目现用 4 字节 UID 卡 */

/* digits[i] 为 0..9 的一位；长度必须恰为 LOCK_PIN_LEN 且逐位相等才返回 1。 */
int lock_cred_pin_match(const uint8_t *digits, uint8_t len);

/* uid_len 必须恰为 LOCK_CARD_UID_LEN 且命中白名单才返回 1；其他长度（7/10 字节等）一律 0。 */
int lock_cred_card_match(const uint8_t *uid, uint8_t uid_len);

/* 演示提示：返回当前默认 PIN 的文字提示（不含真实值），仅用于串口/文档演示说明。 */
const char *lock_cred_pin_hint(void);

#endif /* LOCK_CRED_H */
