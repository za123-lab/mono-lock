#if defined(LOCK_INTEG) || defined(LOCK_ACCESS_INTEG) || defined(LOCK_ACCESS_HOST_TEST)
/*
 * lock_store_frame.c — 存储帧封装 + 完整性校验实现。说明见 lock_store_frame.h。
 * 只依赖注入的 lock_store_medium_t，不含 HAL/RTOS/动态分配。
 * 默认构建不定义启用宏 → 空翻译单元，不改变默认镜像。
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

/* lock_access_store_t.read：严格完整性校验，任何不一致 → ERR_STORE（fail-closed）。 */
static int frame_read(void *ctx, char *buf, uint32_t cap, uint32_t *out_len)
{
    lock_store_frame_t *f = (lock_store_frame_t *)ctx;
    uint8_t *raw = f->buf;
    uint32_t raw_len = 0u;
    uint32_t magic;
    uint32_t seq;
    uint32_t plen;
    uint32_t crc;
    int rc;

    if ((f == NULL) || (buf == NULL) || (cap < 2u)) { return LOCK_ACCESS_STORE_ERR; }
    if (f->medium.read == NULL) { return LOCK_ACCESS_STORE_ERR; }

    rc = f->medium.read(f->medium.ctx, raw, (uint32_t)sizeof(f->buf), &raw_len);
    if (rc == 1) { return LOCK_ACCESS_STORE_NOTFOUND; } /* 介质空白 = 首启动 */
    if (rc < 0) { return LOCK_ACCESS_STORE_ERR; }

    /* 有内容：逐项校验，任一不符都是损坏，绝不当作首次。 */
    if (raw_len > (uint32_t)sizeof(f->buf)) { return LOCK_ACCESS_STORE_ERR; }
    if (raw_len < LOCK_STORE_FRAME_HEADER) { return LOCK_ACCESS_STORE_ERR; }
    magic = get_u32(&raw[0]);
    seq = get_u32(&raw[4]);
    plen = get_u32(&raw[8]);
    crc = get_u32(&raw[12]);
    if (magic != LOCK_STORE_FRAME_MAGIC) { return LOCK_ACCESS_STORE_ERR; }
    /* 长度必须与实际介质内容一致（防尾部截断 / 尾部多余）。 */
    if ((uint64_t)LOCK_STORE_FRAME_HEADER + (uint64_t)plen != (uint64_t)raw_len) { return LOCK_ACCESS_STORE_ERR; }
    /* 调用方缓冲不足视为错误而非静默截断。 */
    if (plen >= cap) { return LOCK_ACCESS_STORE_ERR; }
    if (lock_store_frame_crc32(&raw[LOCK_STORE_FRAME_HEADER], plen) != crc) { return LOCK_ACCESS_STORE_ERR; }

    memcpy(buf, &raw[LOCK_STORE_FRAME_HEADER], plen);
    buf[plen] = '\0';
    if (out_len != NULL) { *out_len = plen; }
    f->seq = seq;
    return LOCK_ACCESS_STORE_OK;
}

/* lock_access_store_t.write：构造完整帧一次写入；超容量或介质写失败 → 失败（保留旧内容由介质决定）。 */
static int frame_write(void *ctx, const char *buf, uint32_t len)
{
    lock_store_frame_t *f = (lock_store_frame_t *)ctx;
    uint8_t *raw = f->buf;
    uint32_t total;

    if ((f == NULL) || (buf == NULL)) { return -1; }
    if (f->medium.write == NULL) { return -1; }
    total = LOCK_STORE_FRAME_HEADER + len;
    if (len == 0u) { return -1; }
    /* 越界保护：有界帧缓冲与介质容量双重限制，禁写未知区域/不截断。 */
    if ((total > (uint32_t)sizeof(f->buf)) || (total > f->medium.capacity)) { return -1; }

    put_u32(&raw[0], LOCK_STORE_FRAME_MAGIC);
    put_u32(&raw[4], f->seq + 1u);
    put_u32(&raw[8], len);
    put_u32(&raw[12], lock_store_frame_crc32((const uint8_t *)buf, len));
    memcpy(&raw[LOCK_STORE_FRAME_HEADER], buf, len);

    if (f->medium.write(f->medium.ctx, raw, total) != 0) { return -1; }
    f->seq += 1u;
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
