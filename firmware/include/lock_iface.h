#ifndef LOCK_IFACE_H
#define LOCK_IFACE_H

#include <stdint.h>
#include "lock_protocol.h"

/*
 * 固件公共接口聚合与适配头（01 维护，docs/27 §2.5 / §8）。
 *
 * 原则（QA23 / 04-05 诊断后定稿）：
 *   - 各业务头是「对应模块声明的唯一来源」；本头只聚合它们，绝不重复声明任何同名结构体/函数。
 *   - 用 __has_include 守卫：业务头存在则 include 并暴露适配，不存在则跳过，使本头在无业务头时也合法。
 *   - 跨模块差异（字符方法码 vs 数值枚举、蜂鸣输入构造等）以「不同名适配函数」统一，不改业务接口。
 *
 * 聚合对象：
 *   - 02 lock_access.h：人员/卡/指纹页/普通 PIN/临时码策略/事件游标 + 存储注入 lock_access_store_t；
 *   - 03 lock_pin_policy.h：临时码与虚位策略 + 校验器 lock_pin_verifier_if_t / 随机源 lock_pin_random_if_t；
 *   - 04 lock_alert.h：门久开/异常报警/夜间勿扰 + 输入 lock_alert_in_t（含完整 lock_auth_state_t）/输出 out；
 *   - 05 lock_event_window.h：离线认证事件窗口 + 数值方法枚举 / uint64 事件号 / SYNC 计划。
 *
 * ===== 全局约定 =====
 *  - 单调时间 now_ms(uint32_t 毫秒)：到期判断 (int32_t)(now - deadline) >= 0，回绕安全。
 *  - 日历 unix_sec(uint32_t 秒)：0 = 未知/未对时；临时码在时间不可信时拒绝。
 *  - 人员编号统一 uint32_t（lock_user_id_t 为其别名），0 = 未绑定/远程；由网关唯一分配、永不复用。
 *  - 指纹页号 uint16_t 0..999：fp_auth 命中页号经 lock_integ_last_finger_page() 取得后传 02 lookup。
 *  - 事件号统一 uint64_t（05 LOCK_EVENT_ID_MAX = 2^53-1）；02 游标应与之一致（无损，整改见诊断 05-4）。
 *  - 所有权：接口无堆分配；结构体由调用方持有；store/verifier/random 注入接口由调用方保证生命周期。
 *
 * ===== 错误返回约定 =====
 *  - 02 lock_access_rc_t：0 成功，负值为错误，数值对齐下方 lock_iface_status_t，另扩展 AUTH(-8)/FORMAT(-9)；
 *    跨模块用 lock_iface_status_norm() 归一。
 *  - 03 lock_pin_temp_status_t / lock_pin_auth_decision_t：均为非负枚举（0=OK/成功），调用方判 ==OK 或按 decision。
 *  - 04 lock_alert_tick：void，无错误码；05 lock_event_window_*：LOCK_EVENT_OK=0，CONFLICT=10 等非负码。
 */

/* 统一错误基准（仅约定数值；02 的 lock_access_rc_t 与之对齐，名称各自保留）。 */
typedef enum
{
    LOCK_IFACE_OK           = 0,
    LOCK_IFACE_ERR_ARG      = -1,
    LOCK_IFACE_ERR_FULL     = -2,
    LOCK_IFACE_ERR_NF       = -3,
    LOCK_IFACE_ERR_CONFLICT = -4,
    LOCK_IFACE_ERR_IO       = -5,
    LOCK_IFACE_ERR_STATE    = -6,
    LOCK_IFACE_ERR_TIME     = -7
} lock_iface_status_t;

/* ---- 聚合各业务头（唯一声明来源）---- */
#if defined(__has_include)
#  if __has_include("lock_access.h")
#    include "lock_access.h"
#    define LOCK_IFACE_HAVE_ACCESS 1
#  endif
#  if __has_include("lock_pin_policy.h")
#    include "lock_pin_policy.h"
#    define LOCK_IFACE_HAVE_PIN_POLICY 1
#  endif
#  if __has_include("lock_alert.h")
#    include "lock_alert.h"
#    define LOCK_IFACE_HAVE_ALERT 1
#  endif
#  if __has_include("lock_event_window.h")
#    include "lock_event_window.h"
#    define LOCK_IFACE_HAVE_EVENT 1
#  endif
#endif

/* 把 02 lock_access_rc_t（-1..-9）归一为 lock_iface_status_t；扩展码 -8/-9 归为 STATE/ARG。 */
static inline lock_iface_status_t lock_iface_status_norm(int rc)
{
    switch (rc)
    {
    case 0:  return LOCK_IFACE_OK;
    case -1: return LOCK_IFACE_ERR_ARG;
    case -2: return LOCK_IFACE_ERR_FULL;
    case -3: return LOCK_IFACE_ERR_NF;
    case -4: return LOCK_IFACE_ERR_CONFLICT;
    case -5: return LOCK_IFACE_ERR_IO;
    case -6: return LOCK_IFACE_ERR_STATE;
    case -7: return LOCK_IFACE_ERR_TIME;
    case -8: return LOCK_IFACE_ERR_STATE; /* AUTH：未登录 */
    case -9: return LOCK_IFACE_ERR_ARG;   /* FORMAT：快照版本/完整性 */
    default: return LOCK_IFACE_ERR_STATE;
    }
}

#ifdef LOCK_IFACE_HAVE_EVENT
/* 适配：01 的字符方法码（'P'/'R'/'F'/'U'/'T'）→ 05 的数值枚举 LOCK_EVENT_METHOD_*；非法返回 0xFF。 */
static inline uint8_t lock_iface_event_method_from_char(char m)
{
    switch (m)
    {
    case 'P': return (uint8_t)LOCK_EVENT_METHOD_PIN;
    case 'R': return (uint8_t)LOCK_EVENT_METHOD_CARD;
    case 'F': return (uint8_t)LOCK_EVENT_METHOD_FP;
    case 'U': return (uint8_t)LOCK_EVENT_METHOD_REMOTE;
    case 'T': return (uint8_t)LOCK_EVENT_METHOD_TEMP;
    default:  return 0xFFu;
    }
}
#endif

#ifdef LOCK_IFACE_HAVE_ALERT
/*
 * 适配：由「完整 lock_auth 状态」+「已去抖门态」+「可信本地时间」构造 04 的输入。
 * 关键（诊断 04）：每拍都传当前完整状态 lock_auth_state(auth)，由 04 自行识别边沿；
 * 不能只传「进入锁定的单拍信号」，否则持续锁定期间的报警节奏会被中断。
 */
static inline void lock_iface_alert_build_in(lock_alert_in_t *in, uint32_t now_ms,
                                             const lock_auth_t *auth,
                                             int door_known, int door_open,
                                             int time_known, uint8_t hour, uint8_t minute)
{
    in->now_ms     = now_ms;
    in->door_known = (uint8_t)(door_known ? 1u : 0u);
    in->door_open  = (uint8_t)(door_open ? 1u : 0u);
    in->auth_state = lock_auth_state(auth); /* 完整状态，而非单拍边沿 */
    in->time_known = (uint8_t)(time_known ? 1u : 0u);
    in->hour       = hour;
    in->minute     = minute;
}
#endif

/*
 * ===== 02/03 有限次临时码「持久化成功后才开锁」流程（01 集成；管理员退出不影响访客用码）=====
 *   1) lock_pin_policy_authorize(...) 返回 LOCK_PIN_AUTH_TEMP_FINITE 与待扣 out(ref,left_before,left_after)；
 *   2) 01 调 02 lock_access_temp_consume(ref, left_before, left_after)（内部消费，不依赖管理员在线）；
 *      保存失败（ERR_STORE）→ 不授权、不 confirm、内存余量保持原值；
 *   3) 保存成功后 lock_pin_policy_confirm_use(p, &out)；再发 T 开锁事件 / lock_auth_attempt(...,1,now)。
 *   管理增删仍走需登录的 lock_access_policy_store / lock_access_temp_left_set；
 *   整份策略快照（ref/截止/上限/余量/校验值/防窥）随 02 持久化，重启以 lock_pin_policy_import 恢复。
 *
 * ===== 05 事件交接约定（01 集成 / 06B）=====
 *   - 认证结果产生处（本地裁决完成后）调用 lock_event_window_record(occurred_ms, method, person, cred_ref,
 *     result, time_trusted)，method 用数值枚举（可由 lock_iface_event_method_from_char 转）；事件号由 05 自增 uint64。
 *   - 重连 SYNC：lock_event_window_sync_begin(after_id,&plan) → 逐条 peek_at 按 id 升序发送 → 游标经
 *     02 lock_access_event_cursor_set 持久化。只补事件、不重发远程开锁。
 */

#endif /* LOCK_IFACE_H */
