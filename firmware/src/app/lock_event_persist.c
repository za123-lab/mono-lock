#if defined(LOCK_INTEG) || defined(LOCK_EVENT_PERSIST_HOST_TEST)
/*
 * lock_event_persist.c —— 离线事件编号高水位持久化适配层实现（纯 C）。
 * 语义与断电保存范围见 lock_event_persist.h。
 *
 * 只做「导出 state → 组 CRC 帧 → 经注入介质读写」，不持有事件正文，不碰 HAL/RTOS。
 *
 * 帧布局（小端，共 32 字节）：
 *   header[16] = magic(4) | version(1) | reserved(3) | payload_len(4) | crc32(4)
 *   payload[16]= last_id(8) | evicted_through(8)
 *   crc32 覆盖 payload。
 */
#include <string.h>

#include "lock_event_persist.h"

/* ---------------- 小端读写（ARMCC 5 / gcc 均可，不依赖端序头文件） ---------------- */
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

    /* payload(16) = last_id(8) | evicted_through(8)，小端；version 只放 header[4]。 */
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

int lock_event_persist_save(lock_event_persist_t *p, const lock_event_window_t *w)
{
    lock_event_window_state_t st;
    uint8_t header[LOCK_EVENT_PERSIST_HEADER];
    uint8_t payload[LOCK_EVENT_PERSIST_PAYLOAD];
    int rc;

    if ((p == NULL) || (p->has_medium == 0u) || (w == NULL))
    {
        return LOCK_EVENT_PERSIST_ERR_ARG;
    }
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

int lock_event_persist_restore(lock_event_persist_t *p, lock_event_window_t *w)
{
    uint8_t buf[LOCK_EVENT_PERSIST_FRAME];
    uint32_t len = 0u;
    lock_event_window_state_t st;
    int rc;

    if ((p == NULL) || (p->has_medium == 0u) || (w == NULL))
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
        /* 介质空白：首启动可保持 last_id=0；但若曾写失败则失败关闭，不静默从 0 重分配。 */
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
#endif /* LOCK_INTEG || LOCK_EVENT_PERSIST_HOST_TEST */
