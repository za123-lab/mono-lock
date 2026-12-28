#ifndef LOCK_EVENT_WINDOW_H
#define LOCK_EVENT_WINDOW_H

/*
 * lock_event_window —— 设备端有限容量离线认证事件窗口（纯 C，无 HAL/RTOS 依赖）。
 *
 * 依据：docs/04 §4.2/§6、docs/27 §6（D1~D4）。
 * 每台已登记设备一个窗口；事件号严格递增、允许跳号、淘汰/重启后不复用。
 * 保存字段仅包括：事件号、原始发生时间、认证方式、脱敏人员编号（网关 userId，
 * 不存姓名/卡号/指纹模板/PIN）、凭据引用（刷卡 UID 4/7/10 字节或指纹页号 0..999，
 * 仅用于恢复后按 docs/04 组 UNLOCK 帧）、成功/失败结果、发生时间是否可信。
 *
 * 单一事实来源与跨组约定（docs/27 §6，整改轮 2026-12-26）：
 *   - 事件号/游标类型统一为 64 位：直接引用 lock_protocol.h 的 lock_sequence_t /
 *     lock_user_id_t / LOCK_UID_MAX_BYTES，值域 1..9007199254740991（2^53-1），
 *     与 02 的接收端持久游标（当前 lock_access.h 仍为 uint32_t，需 02 升级为
 *     lock_sequence_t）无损对齐；不得用 uint32_t 截断。
 *   - 结构体标签固定为 struct lock_event_window（typedef lock_event_window_t），
 *     与 01 lock_iface.h 的前向声明兼容；01 只需 #include "lock_event_window.h"，
 *     不得再重复声明本模块的类型/函数。
 *   - 公共入口签名（与 01 lock_iface.h 约定一致，01 接线直接调用）：
 *       void lock_event_window_init(lock_event_window_t *w);            // 单参数，固定容量
 *       int  lock_event_window_sync_begin(lock_event_window_t *w,
 *                                         lock_sequence_t after_id,
 *                                         uint32_t *count_out);         // 返回待发条数
 *       int  lock_event_window_sync_next(const lock_event_window_t *w,
 *                                        lock_sequence_t after_id,
 *                                        uint32_t *index_io, lock_event_t *out);
 *   另提供 lock_event_window_sync_plan() 读取 CONFLICT 缺口等完整计划信息。
 *   - 方法码：01 链路使用字符 'P'/'R'/'F'/'U'/'T'，本模块内部存储枚举
 *     LOCK_EVENT_METHOD_*，转换函数 lock_event_window_method_from_char() /
 *     lock_event_window_method_char()，不得混用数值当字符。
 *   - 结果码：仅 LOCK_EVENT_RESULT_OK / DENY 两种，不存在“未填即成功”。
 *   - 人员编号：内部/传输统一数字 personId（0 = 未绑定），日志展示另用
 *     lock_event_window_format_display() 输出 "u#42"/"--"；不得把展示字符串当输入。
 *   - 重启恢复：正常重启后由持久层保存的 lock_event_window_state_t（高水位
 *     last_id、已淘汰水位 evicted_through）调用 lock_event_window_restore_state()
 *     恢复，后续 record 从高水位 +1 继续，禁止从 1 重新分配导致旧号复用。
 *     窗口内容本身为 RAM 滚动窗口，重启清空；需补传的历史以持久层为准。
 *
 * RAM 预算（目标 STM32F407ZE，静态分配，容量 64 条）：
 *   sizeof(lock_event_t) = 40 B（id 8、occurred_ms 8、person_id 4、credential_ref 4、
 *     method/result/time_trusted/uid_len 4、uid[10] 10、对齐 2）
 *   sizeof(lock_event_window_t) = 2624 B（64*40=2560 + 元数据 64）
 *   lock_event_window_ram_bytes() 返回编译期实际 sizeof(lock_event_window_t)。
 *   只占用静态 .bss 约 2.6 KiB；不动态分配。参考旧 Node Mock 的 512 条窗口，
 *   本期演示采用 64 条小窗口以覆盖 D1~D4 的淘汰/冲突路径，容量为编译期常量。
 *
 * 真实 C 事件流接入（01 集成 / 06B 进程桥）：
 *   1) 在固件认证结果产生处（UNLOCK 成功 / DENY 拒绝，均在本地判定完成后）
 *      调用 lock_event_window_record()（指纹/密码等，F 传页号）或
 *      lock_event_window_record_uid()（刷卡，传 4/7/10 字节 UID，禁止截断）；
 *      STATE/CARDADD/FPADD 不属于认证事件窗口，由原链路另行输出。
 *   2) 06B 的 sim-bridge 必须复用同一个 C 模拟器进程实例，提供三件事：
 *        - syncSnapshot(afterId)：在该进程内调用 lock_event_window_sync_plan()+
 *          peek_at()/sync_next()，返回 code/count/events/gap（事件来自 format_event）；
 *        - stat()：读取同一模拟器实例当前 authState/cards/fps 应答 STAT；
 *        - subscribe(listener)：把同一实例新 record 的事件转出给 Node。
 *      不得另起第二个 C 进程、第二套时钟或第二份认证逻辑。
 *   3) server/src/sim-sync.js 的 EventSource 接口与上述三项一一对应，不另存
 *      事件、不生成/推断认证结果。
 */

#include <stdint.h>
#include <stddef.h>

#include "lock_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LOCK_EVENT_WINDOW_CAPACITY 64u
#define LOCK_EVENT_ID_MAX LOCK_SEQUENCE_MAX /* docs/04 §2：事件 id 上限 2^53-1 */
#define LOCK_EVENT_TIME_MAX_MS UINT64_C(8640000000000000) /* docs/04 §2：ts 上限 */

/* 刷卡 UID 支持字节长度（docs/04 §2：4、7 或 10 字节，禁止截断）。 */
#define LOCK_EVENT_UID_LEN_4 4u
#define LOCK_EVENT_UID_LEN_7 7u
#define LOCK_EVENT_UID_LEN_10 10u
/* 指纹页号 0..999（0 是合法页号，缺失与 0 必须区分）。 */
#define LOCK_EVENT_FP_PAGE_MAX 999u

/* 认证方式，取值与 docs/04 事件 method 字母一一对应。 */
#define LOCK_EVENT_METHOD_PIN 0u  /* P 普通密码 */
#define LOCK_EVENT_METHOD_CARD 1u /* R 刷卡 */
#define LOCK_EVENT_METHOD_FP 2u   /* F 指纹 */
#define LOCK_EVENT_METHOD_REMOTE 3u /* U 远程（仅记录 C 实际裁决结果） */
#define LOCK_EVENT_METHOD_TEMP 4u /* T 临时密码 */
/*
 * 告警事件方式（docs/04 §4.2 ALERT，非认证事件）：与认证事件共用事件号/回放通道，
 * result 恒 OK；recovered 把 ref_id（active 事件号）打包进 person_id(高 32)/credential_ref(低 32)。
 * UID 不使用；不要把它们当认证方式统计考勤。
 */
#define LOCK_EVENT_METHOD_DOOR_LONG 5u    /* 门久开告警 active（产生） */
#define LOCK_EVENT_METHOD_DOOR_RECOVER 6u /* 门久开告警 recovered（恢复），ref 见上 */

/* 认证结果。 */
#define LOCK_EVENT_RESULT_OK 0u   /* 成功开锁（UNLOCK） */
#define LOCK_EVENT_RESULT_DENY 1u /* 拒绝（DENY） */

/* 通用返回码（业务错误码沿用 docs/04 §5）。 */
#define LOCK_EVENT_OK 0
#define LOCK_EVENT_ERR_ARG 1      /* 参数不合法 */
#define LOCK_EVENT_ERR_SEQ 2      /* 事件号非递增/重复/越界 */
#define LOCK_EVENT_ERR_UID_LEN 3  /* 刷卡 UID 长度不是 4/7/10 字节（明确拒绝，不截断） */
#define LOCK_EVENT_ERR_CRED 4     /* 指纹页号越界/非 F 携带凭据/缺失页号 */
#define LOCK_EVENT_CONFLICT 10    /* 游标早于已淘汰事件（docs/04 §5/§6） */

/* 单条脱敏事件。全部定宽整数/字节数组，不含指针，可直接复制为快照。 */
typedef struct
{
    uint64_t id;             /* 设备事件号，1..2^53-1，唯一递增 */
    uint64_t occurred_ms;    /* 原始发生时间 UTC 毫秒，0 表示未知 */
    uint32_t person_id;      /* 脱敏人员编号（网关 userId，0=未绑定/未知） */
    uint32_t credential_ref; /* F: 指纹页号 0..999；R: 仅 4 字节 UID 时的等值数值，否则 0 */
    uint8_t method;          /* LOCK_EVENT_METHOD_* */
    uint8_t result;          /* LOCK_EVENT_RESULT_* */
    uint8_t time_trusted;    /* 1=发生时间可信，0=未知/待核 */
    uint8_t uid_len;         /* R: 4/7/10；其他方式恒 0 */
    uint8_t uid[LOCK_UID_MAX_BYTES]; /* R: 原始 UID 字节（按序）；其他方式全 0 */
} lock_event_t;

/* 同步结果计划（SYNC afterId 查询）。 */
typedef struct
{
    uint8_t conflict;          /* 1=CONFLICT（游标早于已淘汰事件） */
    uint32_t count;            /* 待回放条数（快照时点） */
    uint64_t after_id;         /* 请求游标 */
    uint64_t first_pending_id; /* 快照中首条待发事件号，0=无 */
    uint64_t last_retained_id; /* 当前窗口最大事件号，0=空 */
    uint64_t gap_from;         /* 缺口起始事件号（含） */
    uint64_t gap_to;           /* 缺口结束事件号（含） */
} lock_event_sync_plan_t;

/* 最近一次 CONFLICT 缺口记录（用于明确显示缺口，不静默跳过）。 */
typedef struct
{
    uint32_t conflict_count; /* 累计 CONFLICT 次数 */
    uint64_t last_after_id;  /* 触发冲突的游标 */
    uint64_t last_gap_from;  /* 缺口起（含） */
    uint64_t last_gap_to;    /* 缺口止（含） */
    uint32_t evicted_count;  /* 累计已淘汰条数 */
    uint64_t evicted_through; /* 已淘汰的最大事件号，0=尚未淘汰 */
    uint32_t retained_count; /* 当前保留条数 */
} lock_event_gap_info_t;

/*
 * 持久化恢复状态（由 02/01 持久层在正常重启前后保存/恢复）：
 *   last_id         设备已分配最大事件号（高水位）；重启后下一个事件号从 +1 继续；
 *   evicted_through 已淘汰最大事件号（0=无淘汰），用于重启后仍能识别游标缺口。
 * 接收端已落盘游标是另一个独立值（02 的 lock_access_event_cursor），不得混用：
 *   设备分配高水位 >= 发送过的最大事件号 >= 接收端已提交游标。
 */
typedef struct
{
    uint64_t last_id;
    uint64_t evicted_through;
} lock_event_window_state_t;

/* 结构体标签固定，兼容 01 lock_iface.h 的前向声明。 */
typedef struct lock_event_window
{
    lock_event_t entries[LOCK_EVENT_WINDOW_CAPACITY];
    uint64_t last_id;          /* 已接收的最后事件号，0=空 */
    uint64_t evicted_through;  /* 已淘汰的最大事件号，0=无淘汰 */
    uint64_t last_gap_after;
    uint64_t last_gap_from;
    uint64_t last_gap_to;
    uint32_t first;            /* 环形窗口最旧条目下标 */
    uint32_t count;            /* 当前保留条数 0..CAP */
    uint32_t evicted_count;
    uint32_t conflict_count;
    uint8_t initialized;
} lock_event_window_t;

/* 初始化（清零并置 initialized）。NULL 安全。固定容量，无第二参数。 */
void lock_event_window_init(lock_event_window_t *w);

/* 本模块静态 RAM 口径：sizeof(lock_event_window_t) 字节（编译期确定）。 */
uint32_t lock_event_window_ram_bytes(void);

/*
 * 追加一条显式事件号的事件（测试/恢复导入用）。id 必须递增（允许跳号），
 * 不允许重复或倒退；窗口满时淘汰最旧一条并记录 evicted_through。
 * 凭据约定：
 *   - R 刷卡：credential_ref 视为 4 字节 UID 的数值（大端），uid_len=4；
 *   - F 指纹：credential_ref 为页号 0..999（0 合法，>999 返回 LOCK_EVENT_ERR_CRED）；
 *   - P/U/T：credential_ref 必须为 0，否则 LOCK_EVENT_ERR_CRED。
 * 返回 LOCK_EVENT_OK / LOCK_EVENT_ERR_ARG / LOCK_EVENT_ERR_SEQ / LOCK_EVENT_ERR_CRED。
 */
int lock_event_window_add(lock_event_window_t *w, uint64_t id, uint64_t occurred_ms,
                          uint8_t method, uint32_t person_id, uint32_t credential_ref,
                          uint8_t result, uint8_t time_trusted);

/*
 * 刷卡事件显式 UID 入口（4/7/10 字节，raw 按卡片顺序；method 必须为 CARD）。
 * 长度不是 4/7/10 返回 LOCK_EVENT_ERR_UID_LEN，绝不截断；uid=NULL 返回 ERR_ARG。
 */
int lock_event_window_add_uid(lock_event_window_t *w, uint64_t id, uint64_t occurred_ms,
                              uint8_t method, uint32_t person_id,
                              const uint8_t *uid, uint8_t uid_len,
                              uint8_t result, uint8_t time_trusted);

/*
 * 真实事件流入口：自动分配下一个递增事件号（last_id+1，1 起），其余同 add。
 * 返回新事件号；参数非法（含凭据非法）或事件号耗尽返回 0（不产生事件、不推进高水位）。
 */
uint64_t lock_event_window_record(lock_event_window_t *w, uint64_t occurred_ms,
                                  uint8_t method, uint32_t person_id,
                                  uint32_t credential_ref, uint8_t result,
                                  uint8_t time_trusted);

/* 真实事件流刷卡入口：自动分配事件号并保存 4/7/10 字节 UID。失败返回 0。 */
uint64_t lock_event_window_record_uid(lock_event_window_t *w, uint64_t occurred_ms,
                                      uint8_t method, uint32_t person_id,
                                      const uint8_t *uid, uint8_t uid_len,
                                      uint8_t result, uint8_t time_trusted);

/*
 * 门久开告警事件入口（docs/04 §4.2 ALERT，非认证事件，不计考勤）：
 *   - recovered=0：active（产生），ref_id 忽略；
 *   - recovered=1：recovered（恢复），ref_id=对应 active 事件号（0=无关联，网关标待核）。
 * 事件号从 last_id+1 自动分配（与认证事件共用序列，SYNC 回放自动包含）；失败返回 0。
 * 内部 method=DOOR_LONG/DOOR_RECOVER，result 恒 OK；recovered 的 ref_id 打包进
 * person_id(高 32)/credential_ref(低 32)，不占用 UID。
 */
uint64_t lock_event_window_record_alert(lock_event_window_t *w, uint64_t occurred_ms,
                                        uint8_t recovered, uint64_t ref_id,
                                        uint8_t time_trusted);

/* 判定/取值辅助（供 net_board 映射与展示；非门久开事件返回 0）。 */
int lock_event_is_door_long(const lock_event_t *ev);
int lock_event_door_long_recovered(const lock_event_t *ev);
uint64_t lock_event_door_long_ref(const lock_event_t *ev);

/*
 * SYNC 查询并登记冲突（01 约定签名，返回待发条数）：
 *   after_id == 0：按 docs/04 §3 从最早保留事件开始，即使已有淘汰也有效；
 *   0 < after_id < evicted_through：返回 LOCK_EVENT_CONFLICT，写入缺口记录，*count_out=0；
 *   其他：返回 LOCK_EVENT_OK，*count_out 为快照时点待发条数（仅 id > after_id）。
 * count_out 可为 NULL（只查询/登记）。
 */
int lock_event_window_sync_begin(lock_event_window_t *w, lock_sequence_t after_id,
                                 uint32_t *count_out);

/* 同上，但输出完整计划信息（首条待发、缺口起止、最大保留号）。plan 不可为 NULL。 */
int lock_event_window_sync_plan(lock_event_window_t *w, lock_sequence_t after_id,
                                lock_event_sync_plan_t *plan);

/*
 * 按 id 升序取 after_id 之后的下一条保留事件（供 01 在 sync_begin 后逐条组帧）：
 *   *index_io 初始为 0，每次返回 1 并推进；无更多返回 0；参数非法返回 -1。
 * 不改变窗口状态。调用方必须先处理 sync_begin 的 CONFLICT（缺口不得静默跳过）。
 */
int lock_event_window_sync_next(const lock_event_window_t *w, lock_sequence_t after_id,
                                uint32_t *index_io, lock_event_t *out);

/* 读取当前保留条数；按 0=最旧 顺序复制第 index 条。成功返回 0，失败 -1。 */
uint32_t lock_event_window_count(const lock_event_window_t *w);
int lock_event_window_peek_at(const lock_event_window_t *w, uint32_t index,
                              lock_event_t *out);
/* 按事件号查找当前保留条目；找到返回 1，否则 0。 */
int lock_event_window_find(const lock_event_window_t *w, uint64_t id,
                           lock_event_t *out);

/* 取缺口/淘汰统计；w 为 NULL 时返回全 0。 */
void lock_event_window_gap_info(const lock_event_window_t *w,
                                lock_event_gap_info_t *out);

/* ---- 正常重启后的事件号高水位恢复（02/01 持久层调用）---- */
/* 导出高水位状态；w 为 NULL 时清零。 */
void lock_event_window_export_state(const lock_event_window_t *w,
                                    lock_event_window_state_t *out);
/*
 * 恢复正常重启前保存的高水位：保留当前 entries 清空（RAM 窗口不保留历史），
 * last_id/evicted_through 按持久值恢复，之后 record 从 last_id+1 继续，旧号不复用。
 * 非法（evicted_through > last_id 或越界）返回 ERR_ARG，不修改窗口。
 */
int lock_event_window_restore_state(lock_event_window_t *w,
                                    const lock_event_window_state_t *st);

/* 认证方式/字符方法码互换（01 链路用字符 'P'/'R'/'F'/'U'/'T'）。 */
char lock_event_window_method_char(uint8_t method);
/* 非法字符返回 0xFF。 */
uint8_t lock_event_window_method_from_char(char method_char);

/*
 * 格式化一条脱敏事件为紧凑传输 JSON（内部传输用，不含姓名/PIN/模板）：
 *   {"id":7,"occurredMs":1700000000123,"kind":"UNLOCK","method":"R",
 *    "result":"ok","personId":42,"timeTrusted":1,"uid":"01020304"}
 *   - personId 为数字，0=未绑定（与 Node 适配器 personId 统一，不使用 "u#42" 字符串）；
 *   - kind 与 result 同时输出且一致（UNLOCK/ok 或 DENY/deny），不省略不可推断；
 *   - R 输出完整大写十六进制 uid（8/14/20 位，对应 4/7/10 字节），绝不截断；
 *   - F 输出 credentialRef（页号 0..999，页 0 也显式输出）；
 *   - P/U/T 不输出 cred/uid 字段。
 * 返回写入长度（不含 NUL），缓冲不足/字段非法返回 -1。
 */
int lock_event_window_format_event(const lock_event_t *ev, char *out, size_t cap);

/*
 * 格式化展示日志用文本（不用于协议传输）：人员显示为 "u#42" 或 "--"，
 * 不包含完整 UID/页号等凭据引用，避免内部传输可还原 UID 原样进入展示日志。
 * 返回写入长度（不含 NUL），缓冲不足返回 -1。
 */
int lock_event_window_format_display(const lock_event_t *ev, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LOCK_EVENT_WINDOW_H */
