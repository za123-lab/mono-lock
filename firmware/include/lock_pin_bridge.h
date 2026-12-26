#ifndef LOCK_PIN_BRIDGE_H
#define LOCK_PIN_BRIDGE_H

#include <stdint.h>
#include "lock_access.h"     /* 02：人员/凭据/临时码策略完整快照 + 真实持久化 */
#include "lock_pin_policy.h" /* 03：临时码与虚位策略裁决 */
#include "lock_auth.h"       /* 01：本地锁定/开锁窗口语义 */

/*
 * Agent 03：L2「密码策略接入」的策略适配层（02 lock_access × 03 lock_pin_policy）。
 *
 * 定位：本层只做「02 与 03 的编排与桥接」，不实现任何第二套裁决或失败计数器：
 *   - 密码匹配/虚位窗口/临时码有效期与耗尽判定，全部由 03 lock_pin_policy_authorize 裁决；
 *   - 有限次扣次与整份策略快照落盘，全部由 02 lock_access_temp_consume / policy_store 负责；
 *   - 本地锁定/开锁窗口/失败计数，仍由 01 的 lock_auth 负责（本层只返回「是否授权」
 *     「是否应记一次失败」，由 01 决定是否调用 lock_auth_attempt）。
 *
 * 有限次临时码「先持久化核销成功，再授权」顺序（docs/27 §4、docs/12、lock_iface.h）：
 *   1) lock_pin_policy_authorize 返回 TEMP_FINITE 时，03 只给待扣 (ref,left_before,left_after)，
 *      内存余量尚未变化；
 *   2) 本层调 02 lock_access_temp_consume(ref,left_before,left_after)（不依赖管理员在线）：
 *      - 成功：完整快照已原子落盘，再调 03 confirm_use 落地内存扣减；
 *      - 失败（含未知写入结果）：不 confirm、不授权，内存与磁盘保持原值（granted=0,store_error=1）；
 *   3) 授权由 01 在 granted==1 后调 lock_auth_attempt(...,1,now) 并发出 T 开锁事件。
 *
 * 其余的 02 接口（lock_access_init/sim_store 等）由 01 负责，本层不接管存储初始化。
 *
 * 说明：本层为纯 C、无 HAL/RTOS/动态分配；实现用
 *   `#if defined(LOCK_INTEG) || defined(LOCK_PIN_BRIDGE_HOST_TEST)` 双重保护，
 *   默认固件构建不编入，保持默认镜像零回归。正式整机接入由 01 在 lock_integ 内调用。
 */

typedef struct
{
    lock_pin_policy_t *pin;    /* 03 策略实例（01 持有） */
    lock_access_t     *access; /* 02 准入实例（01 已 init，含真实 store） */
    uint32_t           rand_seq; /* 内部确定性随机源计数（演示/主机；生产可由 01 注入安全随机） */
} lock_pin_bridge_t;

/* 一次提交的编排结果。decision/deny_reason 为 03 原始裁决。
 *   granted：1 = 可授权（普通码/不限次临时码/有限次已成功落盘并 confirm）；0 = 不授权；
 *   count_failure：1 = 调用方应调 lock_auth_attempt(...,0) 记一次失败（仅 DENIED）；
 *                  0 = 不记失败（开锁窗口内/锁定中/持久化失败均不计密码失败）；
 *   store_error：1 = 有限次临时码落盘失败，已回滚、未授权、未 confirm。 */
typedef struct
{
    lock_pin_auth_decision_t decision;
    lock_pin_deny_reason_t   deny_reason;
    uint8_t granted;
    uint8_t count_failure;
    uint8_t store_error;
    char    ref[LOCK_PIN_POLICY_REF_CHARS + 1u]; /* TEMP_* 命中项 ref（脱敏，仅引用） */
    uint8_t left_before;
    uint8_t left_after;
} lock_pin_bridge_result_t;

/* 绑定 02/03 实例并注入校验器（02 的 PIN 加盐摘要）与内部确定性随机源。
 * 必须在 lock_access_init 与 lock_pin_policy_init 之后调用。 */
void lock_pin_bridge_init(lock_pin_bridge_t *b, lock_pin_policy_t *pin, lock_access_t *access);

/* 用调用方提供的随机源替换内部确定性随机源（生产整机应注入 BSP 真随机；NULL 不改变）。 */
void lock_pin_bridge_bind_random(lock_pin_bridge_t *b, const lock_pin_random_if_t *random);

/* 启动恢复：02 读取已持久化完整策略 → 桥接为 03 快照 → import 全量替换。
 * 返回 0 成功；<0 = 02 读取/格式错误或 03 import 校验失败（不启用默认/半截策略）。 */
int lock_pin_bridge_load(lock_pin_bridge_t *b);

/* 管理增删/防窥变更后整份快照落盘：03 export（pending 可为 NULL）→ 桥接 → 02 policy_store。
 * 返回 02 的 lock_access_rc_t（0 成功；!=0 表示落盘失败，调用方须回滚内存）。需管理员在线。 */
lock_access_rc_t lock_pin_bridge_sync_store(lock_pin_bridge_t *b,
                                            const lock_pin_auth_result_t *pending);

/* 认证一次提交（01 在 key_input SUBMIT 后调用）。完成「先落盘核销、成功才授权」编排。
 * 返回 decision；out 写完整编排结果（不可为 NULL）。本函数不改 lock_auth。
 * 一次提交最多产生一个结果/一次失败指示。 */
lock_pin_auth_decision_t lock_pin_bridge_authenticate(
    lock_pin_bridge_t *b,
    const uint8_t *digits, uint8_t len,
    const lock_pin_clock_t *clock,
    const lock_auth_t *auth,
    uint32_t now_ms,
    lock_pin_bridge_result_t *out);

/* 创建临时码（TEMPPW ADD）：03 temp_add → 整份快照经 02 落盘。返回 03 状态；
 * 持久化结果写入 *store_rc（0=成功；!=OK=落盘失败，已回滚内存新增项，调用方以 store_rc 为准）。 */
lock_pin_temp_status_t lock_pin_bridge_temp_add(
    lock_pin_bridge_t *b,
    const uint8_t *pin_digits, uint8_t pin_len,
    uint32_t expire_sec, uint16_t max_uses,
    const lock_pin_clock_t *clock,
    lock_pin_temp_view_t *created,
    lock_access_rc_t *store_rc);

/* 按 ref 删除临时码（TEMPPW DEL）：03 temp_del → 落盘。持久化失败时用备份回滚内存。
 * 返回 03 状态（NOT_FOUND 等）；持久化结果写入 *store_rc。 */
lock_pin_temp_status_t lock_pin_bridge_temp_del(lock_pin_bridge_t *b, const char *ref,
                                                lock_access_rc_t *store_rc);

/* 设置防窥（虚位）开关并落盘。返回 0 成功；<0 失败（落盘失败时回滚内存）。需管理员在线。 */
int lock_pin_bridge_set_peek(lock_pin_bridge_t *b, int enabled);

#endif /* LOCK_PIN_BRIDGE_H */
