/*
 * TTS 播报队列实现（纯 C）。语义见 tts_queue.h。
 */
#include <stddef.h>
#include "tts_queue.h"

/* now 已到或超过 deadline（含 uint32 回绕）判定：有符号差值 >= 0。 */
static int tq_expired(uint32_t now_ms, uint32_t deadline_ms)
{
    return ((int32_t)(now_ms - deadline_ms) >= 0) ? 1 : 0;
}

/* a 的序号是否早于 b（回绕安全）。 */
static int tq_seq_before(uint32_t a, uint32_t b)
{
    return ((int32_t)(a - b) < 0) ? 1 : 0;
}

uint32_t tts_queue_used(const tts_queue_t *q)
{
    uint32_t i;
    uint32_t n = 0U;

    if (q == NULL)
    {
        return 0U;
    }
    for (i = 0U; i < TTS_QUEUE_SLOTS; i++)
    {
        if (q->slots[i].used != 0U)
        {
            n++;
        }
    }
    return n;
}

static void tq_update_high_water(tts_queue_t *q)
{
    uint32_t u = tts_queue_used(q);

    if (u > q->high_water)
    {
        q->high_water = u;
    }
}

/* 丢弃所有过期槽，累加 dropped_expired。 */
static void tq_purge_expired(tts_queue_t *q, uint32_t now_ms)
{
    uint32_t i;

    for (i = 0U; i < TTS_QUEUE_SLOTS; i++)
    {
        if ((q->slots[i].used != 0U) && (tq_expired(now_ms, q->slots[i].deadline_ms) != 0))
        {
            q->slots[i].used = 0U;
            q->dropped_expired++;
        }
    }
}

/* 返回占用且 id 相同的槽索引，找不到返回 -1。 */
static int tq_find_id(const tts_queue_t *q, uint8_t id)
{
    uint32_t i;

    for (i = 0U; i < TTS_QUEUE_SLOTS; i++)
    {
        if ((q->slots[i].used != 0U) && (q->slots[i].id == id))
        {
            return (int)i;
        }
    }
    return -1;
}

/* 返回第一个空槽索引，找不到返回 -1。 */
static int tq_find_empty(const tts_queue_t *q)
{
    uint32_t i;

    for (i = 0U; i < TTS_QUEUE_SLOTS; i++)
    {
        if (q->slots[i].used == 0U)
        {
            return (int)i;
        }
    }
    return -1;
}

/* 返回序号最早的普通槽索引（only_normal=1）或任意槽（only_normal=0），无则 -1。 */
static int tq_find_oldest(const tts_queue_t *q, int only_normal)
{
    uint32_t i;
    int best = -1;

    for (i = 0U; i < TTS_QUEUE_SLOTS; i++)
    {
        if (q->slots[i].used == 0U)
        {
            continue;
        }
        if ((only_normal != 0) && (q->slots[i].is_lock != 0U))
        {
            continue;
        }
        if ((best < 0) || (tq_seq_before(q->slots[i].seq, q->slots[best].seq) != 0))
        {
            best = (int)i;
        }
    }
    return best;
}

/* 用给定字段填充槽。 */
static void tq_fill(tts_queue_t *q, int idx, uint8_t id, uint8_t is_lock,
                    uint32_t deadline_ms)
{
    q->slots[idx].used = 1U;
    q->slots[idx].is_lock = is_lock;
    q->slots[idx].id = id;
    q->slots[idx].seq = q->seq_next++;
    q->slots[idx].deadline_ms = deadline_ms;
}

static tts_queue_status_t tq_enqueue(tts_queue_t *q, uint8_t id, uint8_t is_lock,
                                     uint32_t deadline_ms, uint32_t now_ms)
{
    int idx;
    int empty;

    if ((q == NULL) || (id == 0U))
    {
        return TTS_Q_INVALID;
    }

    /* 先丢弃过期项，给入队腾空间并保持统计准确。 */
    tq_purge_expired(q, now_ms);

    /* 重复事件合并：同 ID 未过期已存在则不再新增（锁定入队可把普通项升级为锁定）。 */
    idx = tq_find_id(q, id);
    if (idx >= 0)
    {
        if (is_lock != 0U)
        {
            q->slots[idx].is_lock = 1U;
        }
        q->merged++;
        return TTS_Q_MERGED;
    }

    /* 有空槽直接放。 */
    empty = tq_find_empty(q);
    if (empty >= 0)
    {
        tq_fill(q, empty, id, is_lock, deadline_ms);
        q->pushed++;
        tq_update_high_water(q);
        return TTS_Q_OK;
    }

    /* 无空槽。普通项被拒（不覆盖同等普通提示）。 */
    if (is_lock == 0U)
    {
        q->rejected_full++;
        return TTS_Q_REJECTED_FULL;
    }

    /* 锁定项：优先淘汰最早的普通项。 */
    idx = tq_find_oldest(q, 1);
    if (idx >= 0)
    {
        tq_fill(q, idx, id, is_lock, deadline_ms);
        q->evicted++;
        q->pushed++;
        tq_update_high_water(q);
        return TTS_Q_EVICTED;
    }

    /* 全为锁定项：覆盖最早的锁定项。 */
    idx = tq_find_oldest(q, 0);
    tq_fill(q, idx, id, is_lock, deadline_ms);
    q->overwrote_lock++;
    q->pushed++;
    tq_update_high_water(q);
    return TTS_Q_OVERWROTE;
}

void tts_queue_init(tts_queue_t *q)
{
    uint32_t i;

    if (q == NULL)
    {
        return;
    }
    for (i = 0U; i < TTS_QUEUE_SLOTS; i++)
    {
        q->slots[i].used = 0U;
        q->slots[i].is_lock = 0U;
        q->slots[i].id = 0U;
        q->slots[i].seq = 0U;
        q->slots[i].deadline_ms = 0U;
    }
    q->seq_next = 0U;
    q->high_water = 0U;
    q->pushed = 0U;
    q->merged = 0U;
    q->dropped_expired = 0U;
    q->rejected_full = 0U;
    q->evicted = 0U;
    q->overwrote_lock = 0U;
    q->popped = 0U;
}

tts_queue_status_t tts_queue_push(tts_queue_t *q, uint8_t id, uint32_t deadline_ms,
                                  uint32_t now_ms)
{
    return tq_enqueue(q, id, 0U, deadline_ms, now_ms);
}

tts_queue_status_t tts_queue_push_lock(tts_queue_t *q, uint8_t id, uint32_t deadline_ms,
                                       uint32_t now_ms)
{
    return tq_enqueue(q, id, 1U, deadline_ms, now_ms);
}

int tts_queue_pop(tts_queue_t *q, uint32_t now_ms, tts_queue_item_t *out)
{
    int idx = -1;
    uint32_t i;

    if (q == NULL)
    {
        return 0;
    }

    /* 取出前丢弃过期项（错过时限即不发送）。 */
    tq_purge_expired(q, now_ms);

    /* 锁定优先：先选最早的锁定项；无锁定项时再选最早的普通项。 */
    for (i = 0U; i < TTS_QUEUE_SLOTS; i++)
    {
        if ((q->slots[i].used != 0U) && (q->slots[i].is_lock != 0U))
        {
            if ((idx < 0) || (tq_seq_before(q->slots[i].seq, q->slots[idx].seq) != 0))
            {
                idx = (int)i;
            }
        }
    }
    if (idx < 0)
    {
        for (i = 0U; i < TTS_QUEUE_SLOTS; i++)
        {
            if (q->slots[i].used != 0U)
            {
                if ((idx < 0) || (tq_seq_before(q->slots[i].seq, q->slots[idx].seq) != 0))
                {
                    idx = (int)i;
                }
            }
        }
    }

    if (idx < 0)
    {
        return 0;
    }

    if (out != NULL)
    {
        out->id = q->slots[idx].id;
        out->is_lock = q->slots[idx].is_lock;
        out->seq = q->slots[idx].seq;
        out->deadline_ms = q->slots[idx].deadline_ms;
    }
    q->slots[idx].used = 0U;
    q->popped++;
    return 1;
}
