#if defined(LOCK_INTEG) || defined(LOCK_EVENT_PERSIST_HOST_TEST)
/*
 * lock_event_persist.c —— 事件编号高水位持久化适配层实现（纯 C）。
 * 帧布局与 P0-2 语义见 lock_event_persist.h。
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

/* 把窗口当前高水位写盘。成功 OK；写失败置 write_failed 返回 ERR_WRITE。 */
static int persist_write_window(lock_event_persist_t *p, const lock_event_window_t *w)
{
    lock_event_window_state_t st;
    uint8_t header[LOCK_EVENT_PERSIST_HEADER];
    uint8_t payload[LOCK_EVENT_PERSIST_PAYLOAD];
    int rc;

    lock_event_window_export_state(w, &st);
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
    return persist_write_window(p, w);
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

/* 分配成功后持久化失败时，回滚窗口到分配前（含满窗淘汰的旧槽与全部水位）。 */
static void persist_rollback(lock_event_window_t *w, uint64_t old_last, uint64_t old_ev,
                             uint32_t old_evc, uint32_t old_first, uint32_t old_count,
                             int evicted_slot, const lock_event_t *saved_slot)
{
    w->last_id = old_last;
    w->evicted_through = old_ev;
    w->evicted_count = old_evc;
    w->first = old_first;
    w->count = old_count;
    if ((evicted_slot >= 0) && (saved_slot != NULL))
    {
        w->entries[(uint32_t)evicted_slot] = *saved_slot;
    }
}

uint64_t lock_event_persist_record(lock_event_persist_t *p, uint64_t occurred_ms,
                                   uint8_t method, uint32_t person_id,
                                   uint32_t credential_ref, uint8_t result,
                                   uint8_t time_trusted)
{
    lock_event_window_t *w;
    lock_event_t saved_slot;
    uint64_t old_last;
    uint64_t old_ev;
    uint32_t old_evc;
    uint32_t old_first;
    uint32_t old_count;
    int evicted_slot = -1;
    uint64_t id;

    if ((p == NULL) || (p->has_medium == 0u) || (p->bound == 0u) || (p->win == NULL))
    {
        return 0u;
    }
    w = p->win;
    if (w->last_id >= LOCK_EVENT_ID_MAX)
    {
        return 0u; /* 编号耗尽，不回绕、不复用 */
    }

    old_last = w->last_id;
    old_ev = w->evicted_through;
    old_evc = w->evicted_count;
    old_first = w->first;
    old_count = w->count;
    if (w->count >= LOCK_EVENT_WINDOW_CAPACITY)
    {
        evicted_slot = (int)w->first;
        saved_slot = w->entries[w->first];
    }

    id = lock_event_window_record(w, occurred_ms, method, person_id,
                                  credential_ref, result, time_trusted);
    if (id == 0u)
    {
        return 0u; /* 参数非法，窗口未变更 */
    }
    /* 关键：对外返回前必须已持久化新高水位；失败则回滚且不发布该编号。 */
    if (persist_write_window(p, w) != LOCK_EVENT_PERSIST_OK)
    {
        persist_rollback(w, old_last, old_ev, old_evc, old_first, old_count,
                         evicted_slot, (evicted_slot >= 0) ? &saved_slot : NULL);
        return 0u;
    }
    return id;
}

uint64_t lock_event_persist_record_uid(lock_event_persist_t *p, uint64_t occurred_ms,
                                       uint8_t method, uint32_t person_id,
                                       const uint8_t *uid, uint8_t uid_len,
                                       uint8_t result, uint8_t time_trusted)
{
    lock_event_window_t *w;
    lock_event_t saved_slot;
    uint64_t old_last;
    uint64_t old_ev;
    uint32_t old_evc;
    uint32_t old_first;
    uint32_t old_count;
    int evicted_slot = -1;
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
    old_ev = w->evicted_through;
    old_evc = w->evicted_count;
    old_first = w->first;
    old_count = w->count;
    if (w->count >= LOCK_EVENT_WINDOW_CAPACITY)
    {
        evicted_slot = (int)w->first;
        saved_slot = w->entries[w->first];
    }

    id = lock_event_window_record_uid(w, occurred_ms, method, person_id,
                                      uid, uid_len, result, time_trusted);
    if (id == 0u)
    {
        return 0u;
    }
    if (persist_write_window(p, w) != LOCK_EVENT_PERSIST_OK)
    {
        persist_rollback(w, old_last, old_ev, old_evc, old_first, old_count,
                         evicted_slot, (evicted_slot >= 0) ? &saved_slot : NULL);
        return 0u;
    }
    return id;
}
#endif /* LOCK_INTEG || LOCK_EVENT_PERSIST_HOST_TEST */
