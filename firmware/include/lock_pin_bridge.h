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
 * 持久模式约束（独立验收整改）：有限次临时码必须「02 持久化就绪」才可能授权——
 *   未绑定 store、store 无 write 回调、写入失败或结果未知，一律不放行有限码
 *   （authenticate 返回 granted=0、store_error=1；普通码/不限次临时码不受影响）。
 *   本层不掩盖 02「NULL store flush 返回 OK」的演示语义，而是在桥接层先行拦截。
 *
 * 栈风险整改（独立验收整改）：`load` 与 `sync_store` 原各在栈上声明两份快照（各 sizeof 1924，
 *   合计约 3.9 KB，超出 Input 任务约 2 KB 栈）。现改为「受保护的调用方工作区」：
 *   两份快照工作区常驻于调用方持有的 `lock_pin_bridge_t`（.bss），函数栈仅剩指针级；
 *   `ws_busy` 做重入保护（嵌套/回调重入时返回错误而不破坏工作区）。此为主机估计，
 *   ARMCC5 实际栈用量待 Keil 构建复核。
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

    /* 受保护的转换工作区：两份完整快照常驻调用方持有的本结构（.bss），
     * 避免 load/sync 每次在栈上开约 3.9 KB。01 声明本结构时请用 static（勿放栈）。 */
    lock_access_policy_snapshot_t w_acc;  /* 02 快照中转 */
    lock_pin_policy_snapshot_t    w_pin;  /* 03 快照中转 */
    uint8_t                       ws_busy; /* 1=工作区被占用（重入保护） */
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

/* 创建临时码（TEMPPW ADD）：03 temp_add → 整份快照经 02 落盘。
 * 双返回值：返回 03 业务状态（LOCK_PIN_TEMP_*）；持久化结果写入 *store_rc（lock_access_rc_t）。
 * 成功判定必须两者同时满足：status==LOCK_PIN_TEMP_OK 且 store_rc==LOCK_ACCESS_OK。
 * 落盘失败时已回滚内存新增项；建议调用方统一用下方 lock_pin_bridge_temp_succeeded() 判成功。 */
lock_pin_temp_status_t lock_pin_bridge_temp_add(
    lock_pin_bridge_t *b,
    const uint8_t *pin_digits, uint8_t pin_len,
    uint32_t expire_sec, uint16_t max_uses,
    const lock_pin_clock_t *clock,
    lock_pin_temp_view_t *created,
    lock_access_rc_t *store_rc);

/* 按 ref 删除临时码（TEMPPW DEL）：03 temp_del → 落盘。落盘失败时由 02 内存态重新 load 回滚
 * （删除不生效）。返回 03 业务状态；持久化结果写入 *store_rc。成功判定同上（两者同时满足）。 */
lock_pin_temp_status_t lock_pin_bridge_temp_del(lock_pin_bridge_t *b, const char *ref,
                                                lock_access_rc_t *store_rc);

/* ---- 临时码列表 / 按索引详情 / 清空（TEMPPW LIST / 详情 / CLR）----
 * 补齐 03 策略层已有 lock_pin_policy_count/get/prune/temp_clear 的落盘化桥接，供 01 lock_integ
 * 的 TEMPPW 板端命令直接消费，避免 C 侧另写第二套遍历或直接触碰策略内表。 */

/* 有效项数量（TEMPPW LIST 条数）。先按 clock 清理已过期/耗尽项再计数：
 * clock 为 NULL 表示时间不可信、仅按次数耗尽清理（不按时间）。只改内存视图，不落盘；
 * 真正的持久化在增删/清空时统一经 lock_pin_bridge_sync_store。 */
uint8_t lock_pin_bridge_temp_count(lock_pin_bridge_t *b, const lock_pin_clock_t *clock);

/* 按创建顺序读取第 index 个有效项详情（TEMPPW 按索引读详情）。
 * 先按 clock 清理过期/耗尽项。
 * 只回 ref / expire_sec / max_uses / left（lock_pin_temp_view_t），绝不回校验值或明文 PIN。
 * 返回 1 成功；0 表示越界 / 参数错误 / 未初始化。clock 语义同上。 */
int lock_pin_bridge_temp_get(lock_pin_bridge_t *b, const lock_pin_clock_t *clock,
                             uint8_t index, lock_pin_temp_view_t *out);

/* 清空全部临时码（TEMPPW CLR）并整份快照落盘。
 * 仅清临时码，不动普通码/卡/指纹/防窥开关。
 * 返回 0=已清空且落盘成功；<0=lock_access_rc_t
 * （落盘失败已从 02 重新 load 回滚，清空不生效）。
 * 管理员在线与「实板仅隔离测试库执行」由 01 调用方负责。 */
lock_access_rc_t lock_pin_bridge_temp_clear(lock_pin_bridge_t *b);

/* 设置防窥（虚位）开关并落盘。返回 0 成功；<0 失败（落盘失败时回滚内存）。需管理员在线。 */
int lock_pin_bridge_set_peek(lock_pin_bridge_t *b, int enabled);

/* 改普通码前反向冲突检查（docs/42 §2）：返回 1=冲突或无法排除冲突（应拒绝本次改密），
 * 0=可排除冲突。规则：与同长有效临时码同值 → 冲突；仍保存更长有效临时码（仅凭校验值
 * 无法排除其包含完整新普通码）→ 保守拒绝；更短临时码不构成“临时码包含完整普通码”。
 * 只依据当前仍保存的记录；已删除项无原校验材料，不能宣称可判断历史包含关系。 */
int lock_pin_bridge_normal_conflict(const lock_pin_bridge_t *b,
                                    const uint8_t *digits, uint8_t len);

/* 创建/删除的「单一业务结果」便捷判定：仅当 03 状态与 02 持久化结果都成功才为 1。
 * 01 用它即可避免只看 status 忽略 store_rc 的误判。 */
static inline int lock_pin_bridge_temp_succeeded(lock_pin_temp_status_t status,
                                                 lock_access_rc_t store_rc)
{
    return (status == LOCK_PIN_TEMP_OK) && (store_rc == LOCK_ACCESS_OK);
}

#endif /* LOCK_PIN_BRIDGE_H */
