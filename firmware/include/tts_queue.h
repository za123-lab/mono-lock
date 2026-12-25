/*
 * TTS 播报队列（纯 C：无 HAL / RTOS / 动态分配，主机可直接测试）。
 *
 * 用途（docs/17 计划 20261225-05 P0-2、docs/14 §4 Lock→Audio）：
 *   - 4 个静态槽，只存提示 ID、事件序号和播报截止时刻，不保存文案或敏感数据。
 *   - 锁定类提示优先：锁定项可淘汰普通提示（锁定优先淘汰普通提示），锁定项在取出时也优先。
 *   - 零等待：入队/出队均不做阻塞，绝不因队列满而让 Lock 任务等待。
 *   - 重复事件合并：同一 ID 已在队且未过期时，再次入队合并、不重复入队。
 *   - 过期丢弃：取出前先丢弃截止时刻已过的项（now 已到/超过 deadline），
 *     这些项不再发送（发送超时/错过时限即视为失效），并计入 dropped_expired。
 *
 * 时间约定：所有时刻为 uint32 毫秒，按无符号差值经有符号解释判断先后，回绕安全。
 * 调用约定：由单一任务上下文串行调用（目标板为 Audio/Lock 侧）。
 * 边界：本模块只做调度决策，不发送、不解析 GBK；取出的 item 交由 Audio 任务经
 *   tts_catalog_lookup(id) 取字节发送。单向发送结果由 Audio 诊断，不在此反馈播完。
 */
#ifndef TTS_QUEUE_H
#define TTS_QUEUE_H

#include <stdint.h>

/* 静态槽数（固定 4）。锁定与普通共用这 4 个物理槽，由 is_lock 区分。 */
#define TTS_QUEUE_SLOTS 4U

/* 一个物理槽。 */
typedef struct
{
    uint8_t used;         /* 1=占用 */
    uint8_t is_lock;      /* 1=锁定提示，0=普通提示 */
    uint8_t id;           /* 提示 ID（tts_id_t） */
    uint32_t seq;         /* 事件序号，入队时自增分配，用于 FIFO 与回绕安全比较 */
    uint32_t deadline_ms; /* 播报截止时刻，now 已过则视为过期 */
} tts_queue_slot_t;

/* 队列对象与统计（统计只增不减，便于诊断与测试断言）。 */
typedef struct
{
    tts_queue_slot_t slots[TTS_QUEUE_SLOTS];
    uint32_t seq_next;         /* 下一个事件序号 */
    uint32_t high_water;       /* 历史峰值占用槽数 */
    uint32_t pushed;           /* 成功放入（含淘汰后）次数 */
    uint32_t merged;           /* 重复事件合并次数 */
    uint32_t dropped_expired;  /* 取出/入队前丢弃的过期项数 */
    uint32_t rejected_full;    /* 普通项因槽满被拒次数 */
    uint32_t evicted;          /* 锁定入队淘汰普通项次数 */
    uint32_t overwrote_lock;   /* 锁定覆盖旧锁定项次数 */
    uint32_t popped;           /* 被取出待发送的项数 */
} tts_queue_t;

/* 取出的一项。 */
typedef struct
{
    uint8_t id;
    uint8_t is_lock;
    uint32_t seq;
    uint32_t deadline_ms;
} tts_queue_item_t;

/* 入队结果。 */
typedef enum
{
    TTS_Q_OK = 0,            /* 放入空槽成功 */
    TTS_Q_MERGED = 1,        /* 同 ID 未过期已存在，合并（未新增槽） */
    TTS_Q_REJECTED_FULL = 2, /* 普通项，槽全满且无普通可让位，被拒 */
    TTS_Q_EVICTED = 3,       /* 锁定项，淘汰了一个普通项后放入 */
    TTS_Q_OVERWROTE = 4,     /* 锁定项，全为锁定时覆盖最早的锁定项 */
    TTS_Q_INVALID = 5        /* q 为 NULL 或 id==0 */
} tts_queue_status_t;

/* 初始化为空队列，清统计。 */
void tts_queue_init(tts_queue_t *q);

/* 普通提示入队（零等待）。语义见 tts_queue_status_t。 */
tts_queue_status_t tts_queue_push(tts_queue_t *q, uint8_t id, uint32_t deadline_ms,
                                  uint32_t now_ms);

/* 锁定提示入队（零等待，锁定优先淘汰普通提示）。 */
tts_queue_status_t tts_queue_push_lock(tts_queue_t *q, uint8_t id, uint32_t deadline_ms,
                                       uint32_t now_ms);

/*
 * 取出下一个待播项：先丢弃所有过期项，再优先取锁定项（最早序号），否则取普通项（最早序号）。
 * 返回 1 并填充 out；无待播项（空或全过期）返回 0。q 为 NULL 返回 0。
 */
int tts_queue_pop(tts_queue_t *q, uint32_t now_ms, tts_queue_item_t *out);

/* 当前占用槽数；q 为 NULL 返回 0。 */
uint32_t tts_queue_used(const tts_queue_t *q);

#endif /* TTS_QUEUE_H */
