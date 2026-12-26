#if defined(LOCK_INTEG) || defined(LOCK_EVENT_PERSIST_HOST_TEST)
/*
 * lock_event_persist.c —— 事件编号高水位持久化适配层实现（纯 C）。
 *
 * P0-3 读写隔离：record 先持久化「新高水位」成功，才把事件加入 RAM 窗口；
 * 因此任何可被 sync/peek 读到的窗口事件，其高水位必已在介质上；写失败时事件从未入窗，
 * 同步接口不可能读到未持久化事件。事件正文仍不跨重启持久化（docs/17 §4）。
 */
#include <string.h>

#include "lock_event_persist.h"

/* ---------------- 小端读写 ---------------- */
static void le_put_u32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)(v & 0xFFu);
    b[1] = (uint8_t)((v >> 8) & 0xFFu);
    b[2] = (uint8_t)((v >> 16) & 0xFFu);
    b[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t le_get_u32(const uint8_t *b)
{
    return ((uint32_t)b[0]) | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void le_put_u64(uint8_t *b, uint64_t v)
{
    uint32_t i;

    for (i = 0u; i < 8u; i++)
    {
        b[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
    }
}

static uint64_t le_get_u64(const uint8_t *b)
{
    uint64_t v = 0u;
    uint32_t i;

    for (i = 0u; i < 8u; i++)
    {
        v |= ((uint64_t)b[i]) << (8u * i);
    }
    return v;
}

void lock_event_persist_init(lock_event_persist_t *p, const lock_store_medium_t *medium)
{
    if (p == NULL)
    {
        return;
    }
    memset(p, 0, sizeof(*p));
    if ((medium != NULL) && (medium->read != NULL) && (medium->write != NULL) &&
        (medium->capacity >= LOCK_EVENT_PERSIST_FRAME))
    {
        p->medium = *medium;
        p->has_medium = 1u;
    }
}

void lock_event_persist_bind_window(lock_event_persist_t *p, lock_event_window_t *w)
{
    if (p == NULL)
    {
        return;
    }
    p->win = w;
    p->bound = (w != NULL) ? 1u : 0u;
}

uint32_t lock_event_persist_ram_bytes(void)
{
    return (uint32_t)sizeof(lock_event_persist_t);
}

int lock_event_persist_encode(const lock_event_window_state_t *st,
                              uint8_t *header, uint8_t *payload)
{
    uint32_t crc;

    if ((st == NULL) || (header == NULL) || (payload == NULL))
    {
        return LOCK_EVENT_PERSIST_ERR_ARG;
    }
    if ((st->last_id > LOCK_EVENT_ID_MAX) || (st->evicted_through > st->last_id))
    {
        return LOCK_EVENT_PERSIST_ERR_ARG;
    }

    le_put_u64(payload + 0u, st->last_id);
    le_put_u64(payload + 8u, st->evicted_through);
    crc = lock_store_frame_crc32(payload, LOCK_EVENT_PERSIST_PAYLOAD);

    le_put_u32(header + 0u, LOCK_EVENT_PERSIST_MAGIC);
    header[4] = (uint8_t)LOCK_EVENT_PERSIST_VERSION;
    header[5] = 0u;
    header[6] = 0u;
    header[7] = 0u;
    le_put_u32(header + 8u, LOCK_EVENT_PERSIST_PAYLOAD);
    le_put_u32(header + 12u, crc);
    return LOCK_EVENT_PERSIST_OK;
}

int lock_event_persist_decode(const uint8_t *buf, uint32_t len,
                              lock_event_window_state_t *out)
{
    uint32_t magic;
    uint32_t payload_len;
    uint32_t crc;
    uint32_t calc;
    uint8_t version;

    if ((buf == NULL) || (out == NULL))
    {
        return LOCK_EVENT_PERSIST_ERR_ARG;
    }
    if (len != LOCK_EVENT_PERSIST_FRAME)
    {
        return LOCK_EVENT_PERSIST_ERR_FORMAT;
    }
    magic = le_get_u32(buf + 0u);
    version = buf[4];
    payload_len = le_get_u32(buf + 8u);
    crc = le_get_u32(buf + 12u);
    if ((magic != LOCK_EVENT_PERSIST_MAGIC) || (version != (uint8_t)LOCK_EVENT_PERSIST_VERSION) ||
        (payload_len != LOCK_EVENT_PERSIST_PAYLOAD))
    {
        return LOCK_EVENT_PERSIST_ERR_FORMAT;
    }
    calc = lock_store_frame_crc32(buf + LOCK_EVENT_PERSIST_HEADER, LOCK_EVENT_PERSIST_PAYLOAD);
    if (calc != crc)
    {
        return LOCK_EVENT_PERSIST_ERR_FORMAT;
    }
    out->last_id = le_get_u64(buf + LOCK_EVENT_PERSIST_HEADER + 0u);
    out->evicted_through = le_get_u64(buf + LOCK_EVENT_PERSIST_HEADER + 8u);
    if ((out->last_id > LOCK_EVENT_ID_MAX) || (out->evicted_through > out->last_id))
    {
        return LOCK_EVENT_PERSIST_ERR_FORMAT;
    }
    return LOCK_EVENT_PERSIST_OK;
}

/* 直接持久化指定的高水位/淘汰水位（不读取窗口），用于「先持久化后入窗」。 */
static int persist_write_state(lock_event_persist_t *p, uint64_t last, uint64_t ev)
{
    lock_event_window_state_t st;
    uint8_t header[LOCK_EVENT_PERSIST_HEADER];
    uint8_t payload[LOCK_EVENT_PERSIST_PAYLOAD];
    int rc;

    st.last_id = last;
    st.evicted_through = ev;
    rc = lock_event_persist_encode(&st, header, payload);
    if (rc != LOCK_EVENT_PERSIST_OK)
    {
        return rc;
    }
    if (p->medium.write(p->medium.ctx, header, LOCK_EVENT_PERSIST_HEADER,
                        payload, LOCK_EVENT_PERSIST_PAYLOAD) != 0)
    {
        p->write_failed = 1u;
        return LOCK_EVENT_PERSIST_ERR_WRITE;
    }
    return LOCK_EVENT_PERSIST_OK;
}

int lock_event_persist_save(lock_event_persist_t *p, const lock_event_window_t *w)
{
    if ((p == NULL) || (p->has_medium == 0u))
    {
        return LOCK_EVENT_PERSIST_ERR_ARG;
    }
    if (w == NULL)
    {
        w = p->win;
    }
    if (w == NULL)
    {
        return LOCK_EVENT_PERSIST_ERR_ARG;
    }
    return persist_write_state(p, w->last_id, w->evicted_through);
}

int lock_event_persist_restore(lock_event_persist_t *p, lock_event_window_t *w)
{
    uint8_t buf[LOCK_EVENT_PERSIST_FRAME];
    uint32_t len = 0u;
    lock_event_window_state_t st;
    int rc;

    if ((p == NULL) || (p->has_medium == 0u))
    {
        return LOCK_EVENT_PERSIST_ERR_ARG;
    }
    if (w == NULL)
    {
        w = p->win;
    }
    if (w == NULL)
    {
        return LOCK_EVENT_PERSIST_ERR_ARG;
    }
    rc = p->medium.read(p->medium.ctx, buf, (uint32_t)sizeof(buf), &len);
    if (rc < 0)
    {
        return LOCK_EVENT_PERSIST_ERR_MEDIUM;
    }
    if (rc == 1)
    {
        return (p->write_failed != 0u) ? LOCK_EVENT_PERSIST_ERR_FORMAT
                                       : LOCK_EVENT_PERSIST_NOTFOUND;
    }
    rc = lock_event_persist_decode(buf, len, &st);
    if (rc != LOCK_EVENT_PERSIST_OK)
    {
        return rc;
    }
    if (lock_event_window_restore_state(w, &st) != LOCK_EVENT_OK)
    {
        return LOCK_EVENT_PERSIST_ERR_FORMAT;
    }
    return LOCK_EVENT_PERSIST_OK;
}

/*
 * 原子记录（先持久化高水位、后入窗）：
 *   1) 计算 next=last+1，先把高水位 next 持久化成功；
 *   2) 再把事件写入 RAM 窗口（此时才可被 sync 读到）；
 *   3) 若满窗淘汰推进 evicted，补持久化一次；
 *   4) 入窗因参数非法失败则回退高水位（避免预留未用被当缺口），不发布；介质写失败直接不发布。
 */
uint64_t lock_event_persist_record(lock_event_persist_t *p, uint64_t occurred_ms,
                                   uint8_t method, uint32_t person_id,
                                   uint32_t credential_ref, uint8_t result,
                                   uint8_t time_trusted)
{
    lock_event_window_t *w;
    uint64_t old_last;
    uint64_t next;
    uint64_t ev0;
    uint64_t id;

    if ((p == NULL) || (p->has_medium == 0u) || (p->bound == 0u) || (p->win == NULL))
    {
        return 0u;
    }
    w = p->win;
    if (w->last_id >= LOCK_EVENT_ID_MAX)
    {
        return 0u;
    }
    old_last = w->last_id;
    next = old_last + 1u;
    ev0 = w->evicted_through;

    /* 关键：先持久化高水位 next，成功后才入窗——保证「可见 ⟹ 已持久」，杜绝提前可读。 */
    if (persist_write_state(p, next, ev0) != LOCK_EVENT_PERSIST_OK)
    {
        return 0u; /* 介质写失败：事件从未入窗，sync 读不到 */
    }
    id = lock_event_window_record(w, occurred_ms, method, person_id,
                                  credential_ref, result, time_trusted);
    if (id == 0u)
    {
        /* 参数非法：回退高水位到原值，避免把「预留未用」误报为丢失。 */
        (void)persist_write_state(p, old_last, ev0);
        return 0u;
    }
    if (w->evicted_through != ev0)
    {
        (void)persist_write_state(p, id, w->evicted_through);
    }
    return id;
}

uint64_t lock_event_persist_record_uid(lock_event_persist_t *p, uint64_t occurred_ms,
                                       uint8_t method, uint32_t person_id,
                                       const uint8_t *uid, uint8_t uid_len,
                                       uint8_t result, uint8_t time_trusted)
{
    lock_event_window_t *w;
    uint64_t old_last;
    uint64_t next;
    uint64_t ev0;
    uint64_t id;

    if ((p == NULL) || (p->has_medium == 0u) || (p->bound == 0u) || (p->win == NULL))
    {
        return 0u;
    }
    w = p->win;
    if (w->last_id >= LOCK_EVENT_ID_MAX)
    {
        return 0u;
    }
    old_last = w->last_id;
    next = old_last + 1u;
    ev0 = w->evicted_through;

    if (persist_write_state(p, next, ev0) != LOCK_EVENT_PERSIST_OK)
    {
        return 0u;
    }
    id = lock_event_window_record_uid(w, occurred_ms, method, person_id,
                                      uid, uid_len, result, time_trusted);
    if (id == 0u)
    {
        (void)persist_write_state(p, old_last, ev0);
        return 0u;
    }
    if (w->evicted_through != ev0)
    {
        (void)persist_write_state(p, id, w->evicted_through);
    }
    return id;
}
#endif /* LOCK_INTEG || LOCK_EVENT_PERSIST_HOST_TEST */
