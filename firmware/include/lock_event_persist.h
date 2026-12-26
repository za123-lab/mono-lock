#ifndef LOCK_EVENT_PERSIST_H
#define LOCK_EVENT_PERSIST_H

#include <stdint.h>

#include "lock_event_window.h"
#include "lock_store_frame.h"

/*
 * lock_event_persist —— 离线事件编号「高水位」持久化适配层（纯 C，无 HAL/RTOS 依赖）。
 *
 * 定位与边界（docs/04 §6.5、docs/17 §4、docs/27 §6、Agent 05 独占本文件及 .c）：
 *   - 只负责把 lock_event_window 的「高水位状态」lock_event_window_state_t
 *     （last_id + evicted_through，各 8 字节）序列化为带 CRC 的定长帧，
 *     经「注入的存储介质」落盘与读回，再调用 lock_event_window_export_state()/
 *     restore_state() 完成导出/恢复。事件窗口内的条目正文（未上传事件）仍为 RAM 滚动窗口，
 *     **不**随本模块持久化。
 *   - 复用 02 的存储抽象 lock_store_medium_t（read/write）与 lock_store_frame_crc32()，
 *     不新开任何 Flash 区域、不直接调用 HAL/驱动；具体落到哪个已核扇区由 01 在集成时
 *     注入（与 02 的 W25Q128 隔离区协调，partition 未核实前不得注入）。
 *   - 断电前未上传记录保存范围（明确口径，对齐 docs/17 §4「不能推断断电前未上传记录已持久化」）：
 *       * 持久化：last_id（已分配最大事件号）、evicted_through（已淘汰最大事件号）；
 *       * 不持久化：窗口中尚未被网关确认的认证事件正文本身；
 *       * 因此重启后「事件号从 last_id+1 继续、旧号永不复用」得到保证，但断电瞬间
 *         尚未 SYNC 出队的事件不能保证补传；网关以已落盘游标为依据，缺口由 CONFLICT
 *         流程人工核对（docs/04 §6.6）。
 *   - 失败关闭：save 仅在介质完整落盘（介质实现保证擦写+读回校验）后返回 OK；任何写失败
 *     置 write_failed，此后即便介质仍是空白，restore 也返回 ERR_FORMAT 而非 NOTFOUND，
 *     避免「保存失败后重启 → 被误判首次启动 → 从 0 重新分配导致旧号复用」。
 *
 * 帧布局（小端，共 32 字节，复用 lock_store_frame 的 16B 头 + 载荷 + CRC32 风格）：
 *   header[16] = magic(4) | version(1) | reserved(3) | payload_len(4) | crc32(4)
 *   payload[16]= last_id(8) | evicted_through(8)
 *   crc32 覆盖 payload（IEEE 802.3，lock_store_frame_crc32）。
 *
 * 与 01 的接口约定（01 集成时调用，01 独占 lock_integ.c 与 Keil 工程）：
 *   1) 启动初始化后、首次 lock_event_window_record() 之前：
 *        lock_event_persist_init(&s_evpersist, &s_evps_medium); // medium 指向已核区
 *        if (lock_event_persist_restore(&s_evpersist, &s_evwin) == LOCK_EVENT_PERSIST_ERR_FORMAT)
 *            => 进入失败关闭/维护态，不得从 0 重分配；NOTFOUND=首次启动保持 last_id=0。
 *   2) 每次成功 lock_event_window_record()/record_uid() 之后（或按节流策略）：
 *        lock_event_persist_save(&s_evpersist, &s_evwin);
 *      写失败时保持事件窗口可用但记录故障，下次重试；不得把失败报成保存成功。
 *   3) 本模块不改动 lock_event_window_t 的任何字段语义，只读写 state。
 */

#define LOCK_EVENT_PERSIST_MAGIC   0x31575645u /* 小端字节序列 'E','V','W','1' */
#define LOCK_EVENT_PERSIST_VERSION 1u
#define LOCK_EVENT_PERSIST_HEADER  16u
#define LOCK_EVENT_PERSIST_PAYLOAD 16u
#define LOCK_EVENT_PERSIST_FRAME   (LOCK_EVENT_PERSIST_HEADER + LOCK_EVENT_PERSIST_PAYLOAD)

/* 返回码。 */
#define LOCK_EVENT_PERSIST_OK          0
#define LOCK_EVENT_PERSIST_NOTFOUND    1  /* 介质空白（首次启动） */
#define LOCK_EVENT_PERSIST_ERR_ARG    (-1) /* 空指针/未初始化/越界参数 */
#define LOCK_EVENT_PERSIST_ERR_FORMAT (-2) /* magic/version/长度/CRC/状态非法，或写失败后空白 */
#define LOCK_EVENT_PERSIST_ERR_MEDIUM (-3) /* 介质读返回负值 */
#define LOCK_EVENT_PERSIST_ERR_WRITE  (-4) /* 介质写返回非 0 */

typedef struct
{
    lock_store_medium_t medium; /* 注入的存储介质（read/write 语义见 lock_store_frame.h） */
    uint8_t has_medium;         /* 1=已注入可用介质 */
    uint8_t write_failed;       /* 1=本实例发生过写失败：之后空白不判 NOTFOUND */
} lock_event_persist_t;

/* 初始化：拷贝 medium（可为 NULL 表示暂不可用），清 write_failed。 */
void lock_event_persist_init(lock_event_persist_t *p, const lock_store_medium_t *medium);

/* 本模块静态 RAM 口径：sizeof(lock_event_persist_t)（编译期确定）。 */
uint32_t lock_event_persist_ram_bytes(void);

/*
 * 把高水位状态编码为定长 header(16)+payload(16)。header/payload 缓冲不得为 NULL。
 * state 非法（last_id 越界或 evicted_through > last_id）返回 ERR_ARG。
 */
int lock_event_persist_encode(const lock_event_window_state_t *st,
                              uint8_t *header, uint8_t *payload);

/*
 * 解码连续整帧 buf(len) 为高水位状态。校验 magic/version/payload_len/CRC 及状态合法性。
 * 成功返回 OK；格式/CRC/状态非法返回 ERR_FORMAT；参数非法返回 ERR_ARG。
 */
int lock_event_persist_decode(const uint8_t *buf, uint32_t len,
                              lock_event_window_state_t *out);

/* 从窗口导出高水位并写盘。成功 OK；写失败 ERR_WRITE（并置 write_failed）；参数错 ERR_ARG。 */
int lock_event_persist_save(lock_event_persist_t *p, const lock_event_window_t *w);

/*
 * 读盘并恢复到窗口：
 *   OK        = 成功恢复高水位（窗口条目清空，last_id/evicted_through 生效，旧号不复用）；
 *   NOTFOUND  = 介质空白且从未发生写失败（首次启动；窗口保持原状）；
 *   ERR_FORMAT= 帧损坏/状态非法，或曾写失败后介质空白（失败关闭，不静默从 0 开始）；
 *   ERR_MEDIUM= 介质读错误；ERR_ARG= 参数/未注入介质。
 */
int lock_event_persist_restore(lock_event_persist_t *p, lock_event_window_t *w);

#endif /* LOCK_EVENT_PERSIST_H */
