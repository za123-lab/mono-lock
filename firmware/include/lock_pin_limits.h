#ifndef LOCK_PIN_LIMITS_H
#define LOCK_PIN_LIMITS_H

/*
 * 可变长度 PIN 公共边界（docs/42 §3 B1）。
 *
 * 目标：普通 PIN 与临时 PIN 均为 6～12 位 ASCII 数字，默认六位，保留前导零。
 * B1 定义公共边界；B2～B5 已按分段计划接入固件凭据/存储、键盘、传输与网关/网页/Mock。
 * 网关仅对 HELLO 固件标识声明 -p12 长码能力的设备下发 7～12 位 PIN。
 *
 * 注意：LOCK_PIN_INPUT_MAX 是键盘输入/防窥混串的总长上限（防窥用），
 * 不是凭据长度；不要把旧六位数组直接扩为十二位并按十二位计算摘要。
 */

#define LOCK_PIN_MIN_LEN     6u   /* 凭据最小长度（ASCII 数字） */
#define LOCK_PIN_MAX_LEN     12u  /* 凭据最大长度（ASCII 数字） */
#define LOCK_PIN_DEFAULT_LEN 6u   /* 默认生成/旧六位凭据长度 */
#define LOCK_PIN_INPUT_MAX   16u  /* 键盘输入缓冲与防窥混串总长上限 */
#define LOCK_PIN_TEXT_CAP    (LOCK_PIN_MAX_LEN + 1u) /* 最大长度 ASCII 文本 + 结尾 NUL */

#endif /* LOCK_PIN_LIMITS_H */
