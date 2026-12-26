#if defined(LOCK_INTEG) || defined(LOCK_ACCESS_INTEG) || defined(LOCK_ACCESS_HOST_TEST)
/*
 * lock_store_frame.c — 存储帧封装 + 完整性校验实现。说明见 lock_store_frame.h。
 * 默认构建不定义启用宏 → 空翻译单元，不改变默认镜像（01 Keil 集成隔离）。
 * 只依赖注入的 lock_store_medium_t，不含 HAL/RTOS/动态分配。
 *
 * 有界实现：read 直接复用调用方缓冲；write 仅在栈上构造 16 B 帧头，payload 以调用方
 * 指针传给介质两段式写入。函数栈帧为常数级，不放置 LOCK_STORE_MEDIUM_MAX 级数组。
 */
#include <string.h>

#include "lock_store_frame.h"

/* ---- 小端编解码 ---- */
static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t lock_store_frame_crc32(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;
    uint32_t k;

    if (data == NULL) { return 0u; }
    for (i = 0u; i < len; i++)
    {
        crc ^= (uint32_t)data[i];
        for (k = 0u; k < 8u; k++)
        {
            if ((crc & 1u) != 0u) { crc = (crc >> 1) ^ 0xEDB88320u; }
            else { crc >>= 1; }
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* lock_access_store_t.read：严格完整性校验，任何不一致 → ERR_STORE（fail-closed）。
 * 直接复用调用方缓冲承载整帧（cap 必须容纳 raw_len），校验后把 payload 前移 16 B。 */
static int frame_read(void *ctx, char *buf, uint32_t cap, uint32_t *out_len)
{
    lock_store_frame_t *f = (lock_store_frame_t *)ctx;
    uint8_t *raw = (uint8_t *)buf;
    uint32_t raw_len = 0u;
    uint32_t magic;
    uint32_t seq;
    uint32_t plen;
    uint32_t crc;
    int rc;

    if ((f == NULL) || (buf == NULL) || (cap < (LOCK_STORE_FRAME_HEADER + 1u)))
    {
        return LOCK_ACCESS_STORE_ERR;
    }
    if (f->medium.read == NULL) { return LOCK_ACCESS_STORE_ERR; }

    rc = f->medium.read(f->medium.ctx, raw, cap, &raw_len);
    if (rc == 1)
    {
        /* 写失败后介质即使仍空白也不得回退成「首次启动」而装载演示默认权限。 */
        if (f->write_failed != 0u) { return LOCK_ACCESS_STORE_ERR; }
        return LOCK_ACCESS_STORE_NOTFOUND;
    }
    if (rc < 0) { return LOCK_ACCESS_STORE_ERR; }
    if ((raw_len < LOCK_STORE_FRAME_HEADER) || (raw_len > cap)) { return LOCK_ACCESS_STORE_ERR; }

    /* 有内容：逐项校验，任一不符都是损坏，绝不当作首次。 */
    magic = get_u32(&raw[0]);
    seq = get_u32(&raw[4]);
    plen = get_u32(&raw[8]);
    crc = get_u32(&raw[12]);
    if (magic != LOCK_STORE_FRAME_MAGIC) { return LOCK_ACCESS_STORE_ERR; }
    /* 长度必须与实际介质内容一致（防尾部截断 / 尾部多余）。 */
    if ((uint64_t)LOCK_STORE_FRAME_HEADER + (uint64_t)plen != (uint64_t)raw_len)
    {
        return LOCK_ACCESS_STORE_ERR;
    }
    /* 载荷必须能放进调用方缓冲并保留 '\0'（plen < cap 由 total<=cap 且头 16 B 保证）。 */
    if ((plen == 0u) || (plen >= cap)) { return LOCK_ACCESS_STORE_ERR; }
    if (lock_store_frame_crc32(&raw[LOCK_STORE_FRAME_HEADER], plen) != crc)
    {
        return LOCK_ACCESS_STORE_ERR;
    }

    memmove(raw, &raw[LOCK_STORE_FRAME_HEADER], plen);
    buf[plen] = '\0';
    if (out_len != NULL) { *out_len = plen; }
    f->seq = seq;
    return LOCK_ACCESS_STORE_OK;
}

/* lock_access_store_t.write：16 B 帧头 + 调用方 payload 两段交给介质；
 * 介质全部落盘并读回校验成功才返回 0。任何失败置 write_failed，后续 read 不得判 NOTFOUND。 */
static int frame_write(void *ctx, const char *buf, uint32_t len)
{
    lock_store_frame_t *f = (lock_store_frame_t *)ctx;
    uint8_t hdr[LOCK_STORE_FRAME_HEADER];
    uint32_t total;

    if (f == NULL) { return -1; }
    if ((buf == NULL) || (len == 0u) || (f->medium.write == NULL))
    {
        f->write_failed = 1u;
        return -1;
    }
    if (len > (LOCK_STORE_MEDIUM_MAX - LOCK_STORE_FRAME_HEADER))
    {
        f->write_failed = 1u;
        return -1; /* 越界保护，禁写未知区域 */
    }
    total = LOCK_STORE_FRAME_HEADER + len;
    if (total > f->medium.capacity)
    {
        f->write_failed = 1u;
        return -1;
    }

    put_u32(&hdr[0], LOCK_STORE_FRAME_MAGIC);
    put_u32(&hdr[4], f->seq + 1u);
    put_u32(&hdr[8], len);
    put_u32(&hdr[12], lock_store_frame_crc32((const uint8_t *)buf, len));

    if (f->medium.write(f->medium.ctx, hdr, LOCK_STORE_FRAME_HEADER,
                        (const uint8_t *)buf, len) != 0)
    {
        f->write_failed = 1u;
        return -1;
    }
    f->seq += 1u;
    f->write_failed = 0u;
    return 0;
}

void lock_store_frame_init(lock_store_frame_t *f, const lock_store_medium_t *medium)
{
    if (f == NULL) { return; }
    memset(f, 0, sizeof(*f));
    if (medium != NULL) { f->medium = *medium; }
}

void lock_store_frame_bind(lock_store_frame_t *f, lock_access_store_t *out)
{
    if (out == NULL) { return; }
    out->read = frame_read;
    out->write = frame_write;
    out->ctx = f;
}
#endif /* LOCK_INTEG || LOCK_ACCESS_INTEG || LOCK_ACCESS_HOST_TEST */
