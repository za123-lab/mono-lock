#ifndef LOCK_EVENT_PERSIST_H
#define LOCK_EVENT_PERSIST_H

#include <stdint.h>

#include "lock_event_window.h"
#include "lock_store_frame.h"

/*
 * lock_event_persist —— 离线事件编号「高水位」持久化适配层（纯 C，无 HAL/RTOS 依赖）。
 *
 * 定位与边界（docs/04 §6.5、docs/17 §4、docs/27 §6、Agent 05 独占本文件及 .c）：
 *   - 只负责把 lock_event_window 的高水位状态 lock_event_window_state_t（last_id +
 *     evicted_through）序列化为带 CRC 的定长帧，经「注入的存储介质」落盘/读回，并完成
 *     window 的 export/restore。事件窗口条目正文（未上传事件）仍为 RAM 滚动窗口，不持久化。
 *   - 复用 02 的 lock_store_medium_t（read/write）与 lock_store_frame_crc32()，不新开 Flash、
 *     不碰 HAL/驱动；落地扇区由 01 注入（未核区不得注入）。
 *
 * P0-2 整改（跨重启编号唯一性）：
 *   - 旧缺陷：先 record 发布编号、后 save 高水位；save 失败后重启 restore 到旧高水位，
 *     已发布编号被重复分配。write_failed 仅在 RAM，重启丢失。
 *   - 新保证：**对外返回编号 = 高水位已成功持久化**。使用绑定式
 *       lock_event_persist_bind_window(p, &w) + lock_event_persist_record()/record_uid()：
 *     内部先由 lock_event_window_record 在 RAM 分配并写窗口，随即持久化新高水位；持久化失败
 *     则回滚该窗口变更（含满窗淘汰的旧槽与水位）并返回 0（该编号**不对外发布**）。因此
 *     任何 record 返回的编号，其高水位必已在介质上；重启 restore 后从该高水位 +1 继续，
 *     已发布编号永不复用。掉电发生在持久化之前时，编号尚未返回（未发布），可安全复用。
 *   - 预留机制评估：因本轮事件正文不持久化，若采用「块预留区间」会在重启时把区间内可能
 *     已发布的编号整段跳过，产生「预留跳号」，与 P1-3「区分从未使用的编号与已产生但正文
 *     丢失」冲突；故采用「每号发布前原子持久化 + 失败回滚」而非块预留。演示规模（64 条窗口）
 *     下每事件一次 Flash 帧写可接受；Flash 擦写寿命与写放大在 docs/38 评估。
 *   - 失败关闭：save/record 写失败置 write_failed；此后即便介质仍为空，restore 也返回
 *     ERR_FORMAT 而非 NOTFOUND，避免「保存失败后重启 → 误判首启动 → 从 0 重分配复用旧号」。
 *
 * 断电前未上传记录的保存范围（对齐 docs/17 §4）：持久化 last_id/evicted_through 高水位；
 * 不持久化未上传事件正文。重启后事件号从 last_id+1 继续、旧号不复用，但断电瞬间未 SYNC
 * 出队的事件正文不保证补传；正文丢失由 P1-3 缺口检测在同步时显式报 CONFLICT。
 *
 * 帧布局（小端，16B 头 + 16B 载荷 + CRC32，共 32B）：
 *   header[16]=magic('EVW1')|ver|rsvd|payload_len|crc32 ; payload[16]=last_id(8)|evicted(8)
 *
 * 01 接入顺序（01 独占 lock_integ / Keil 工程）：
 *   lock_event_persist_init(&s_evp, &medium);      // 已核介质的 lock_store_medium_t
 *   lock_event_persist_bind_window(&s_evp, &s_evwin);
 *   rr = lock_event_persist_restore(&s_evp, &s_evwin); // OK / NOTFOUND(首启) / ERR_* 失败关闭
 *   id = lock_event_persist_record(&s_evp, ...);   // 原子：返回即已持久化高水位；0=失败不发布
 *   // 不得再用「先 lock_event_window_record 后 lock_event_persist_save」的旧流程（有复用风险）。
 */

#define LOCK_EVENT_PERSIST_MAGIC   0x31575645u /* 小端字节序列 'E','V','W','1' */
#define LOCK_EVENT_PERSIST_VERSION 1u
#define LOCK_EVENT_PERSIST_HEADER  16u
#define LOCK_EVENT_PERSIST_PAYLOAD 16u
#define LOCK_EVENT_PERSIST_FRAME   (LOCK_EVENT_PERSIST_HEADER + LOCK_EVENT_PERSIST_PAYLOAD)

#define LOCK_EVENT_PERSIST_OK          0
#define LOCK_EVENT_PERSIST_NOTFOUND    1
#define LOCK_EVENT_PERSIST_ERR_ARG    (-1)
#define LOCK_EVENT_PERSIST_ERR_FORMAT (-2)
#define LOCK_EVENT_PERSIST_ERR_MEDIUM (-3)
#define LOCK_EVENT_PERSIST_ERR_WRITE  (-4)

typedef struct
{
    lock_store_medium_t medium;         /* 注入介质 */
    lock_event_window_t *win;           /* 绑定窗口（record/restore/save 缺省目标） */
    uint8_t has_medium;                 /* 1=介质可用 */
    uint8_t bound;                      /* 1=已绑定窗口，record 可用 */
    uint8_t write_failed;               /* 1=本实例发生过写失败（失败关闭观测） */
} lock_event_persist_t;

void lock_event_persist_init(lock_event_persist_t *p, const lock_store_medium_t *medium);

/* 绑定窗口（record/record_uid 必须绑定；record 失败回滚、成功即已持久化高水位）。 */
void lock_event_persist_bind_window(lock_event_persist_t *p, lock_event_window_t *w);

uint32_t lock_event_persist_ram_bytes(void);

/* 编码/解码高水位帧（测试/复用用）。header/payload 缓冲不得为 NULL。 */
int lock_event_persist_encode(const lock_event_window_state_t *st,
                              uint8_t *header, uint8_t *payload);
int lock_event_persist_decode(const uint8_t *buf, uint32_t len,
                              lock_event_window_state_t *out);

/* 便捷保存当前窗口高水位（w 为 NULL 时用绑定窗口）。成功 OK，写失败 ERR_WRITE。 */
int lock_event_persist_save(lock_event_persist_t *p, const lock_event_window_t *w);

/* 读盘恢复（w 为 NULL 时用绑定窗口）：OK/NOTFOUND/ERR_FORMAT/ERR_MEDIUM/ERR_ARG。 */
int lock_event_persist_restore(lock_event_persist_t *p, lock_event_window_t *w);

/*
 * 原子分配并持久化一条事件（P0-2 核心）：返回的编号其高水位已持久化；持久化失败回滚并返回 0。
 * 参数/凭据非法、事件号耗尽返回 0（不产生事件、不推进高水位）。需先 bind_window。
 */
uint64_t lock_event_persist_record(lock_event_persist_t *p, uint64_t occurred_ms,
                                   uint8_t method, uint32_t person_id,
                                   uint32_t credential_ref, uint8_t result,
                                   uint8_t time_trusted);

uint64_t lock_event_persist_record_uid(lock_event_persist_t *p, uint64_t occurred_ms,
                                       uint8_t method, uint32_t person_id,
                                       const uint8_t *uid, uint8_t uid_len,
                                       uint8_t result, uint8_t time_trusted);

#endif /* LOCK_EVENT_PERSIST_H */
