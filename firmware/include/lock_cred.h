#ifndef LOCK_CRED_H
#define LOCK_CRED_H

#include <stdint.h>
#include "lock_pin_limits.h"

/*
 * 本地凭据比对与运行时凭据表（纯 C，无 HAL / RTOS / 动态分配，主机可直接单测）。
 *
 * 定位（docs/27 §2.5、§3）：
 *   - 本模块只负责「给定一组凭据，判断 PIN / 卡是否命中」，不做人员归属、不做持久化；
 *   - 02 组通过 lock_cred_set_table() 注入动态凭据表（从 lock_access 名册/绑定派生），
 *     实现「按人员权限」的可替换存储；未注入时回落到演示初始配置（lock_demo_config）。
 *   - 指纹命中页号由 fp_auth 提供，人员权限查询归 02（lock_access），不在此模块。
 *
 * 演示凭据的修改与批量维护见 lock_demo_config.c 顶部注释；本模块不含任何明文日志或回显。
 */

#define LOCK_PIN_LEN LOCK_PIN_DEFAULT_LEN /* 兼容旧名：默认/演示六位；匹配以 entry.len 为准 */
#define LOCK_CARD_UID_LEN 4u     /* 本项目现用 4 字节 UID 卡（7/10 字节级联卡本版拒绝） */

/* 运行时凭据表容量（仅上限，非法/超量由上层拒绝）。 */
#define LOCK_CRED_MAX_PINS  4u
#define LOCK_CRED_MAX_CARDS 16u

/* 一条 PIN 凭据：digits 为 0..9 的一位（不是 ASCII），len 为实际长度 6～12，valid=1 表示启用。 */
typedef struct
{
    uint8_t digits[LOCK_PIN_MAX_LEN];
    uint8_t len;
    uint8_t valid;
} lock_cred_pin_entry_t;

/* 一条卡凭据：uid 为 LOCK_CARD_UID_LEN 字节，valid=1 表示启用。 */
typedef struct
{
    uint8_t uid[LOCK_CARD_UID_LEN];
    uint8_t valid;
} lock_cred_card_entry_t;

/*
 * 运行时凭据表。所有权：调用方持有结构体本身；lock_cred_set_table() 会整份拷入内部静态表，
 * 之后外部可立即复用/释放该结构。匹配时只认 valid 位为 1 的前 count 项。
 */
typedef struct
{
    lock_cred_pin_entry_t  pins[LOCK_CRED_MAX_PINS];
    uint8_t                pin_count;
    lock_cred_card_entry_t cards[LOCK_CRED_MAX_CARDS];
    uint8_t                card_count;
} lock_cred_table_t;

/* 把表重置为「空凭据」（无任何 PIN/卡命中）。t 为空无操作。 */
void lock_cred_table_init_empty(lock_cred_table_t *t);

/* 用演示初始配置填充表（演示数据见 lock_demo_config.c）。t 为空无操作。 */
void lock_cred_table_from_demo(lock_cred_table_t *t);

/*
 * 注入运行时凭据表（02 动态凭据接入点）。t 非空：整份拷入内部静态表并启用；
 * t 为空：清除注入，下次比对回落到演示初始配置。返回后外部结构不再被引用。
 */
void lock_cred_set_table(const lock_cred_table_t *t);

/* 只读取得当前生效的凭据表（若从未设置过，会先加载演示初始配置）。返回内部只读指针。 */
const lock_cred_table_t *lock_cred_get_table(void);

/* digits[i] 为 0..9 的一位；len 为 6～12 且与某项有效 PIN 的实际长度、逐位均一致才返回 1。 */
int lock_cred_pin_match(const uint8_t *digits, uint8_t len);

/* uid_len 恰为 LOCK_CARD_UID_LEN 且命中任一有效卡才返回 1；其他长度（7/10 字节等）一律 0。 */
int lock_cred_card_match(const uint8_t *uid, uint8_t uid_len);

/* 演示提示：返回当前默认 PIN 的文字提示（不含真实值），仅用于串口/文档演示说明。 */
const char *lock_cred_pin_hint(void);

#endif /* LOCK_CRED_H */
