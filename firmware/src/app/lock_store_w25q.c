#if defined(LOCK_INTEG) || defined(LOCK_ACCESS_INTEG) || defined(LOCK_ACCESS_HOST_TEST)
/*
 * lock_store_w25q.c — 人员凭据快照的 W25Q128 隔离区存储适配器实现。
 * 说明与边界见 lock_store_w25q.h。纯 C，无 HAL/RTOS/动态分配。
 * 默认构建不定义启用宏 → 空翻译单元，不改变默认镜像。
 *
 * 关键不变量：
 *   1) 未确认分区（partition_confirmed=0）或几何非法：init 失败，绝不访问 Flash。
 *   2) 所有 Flash 事务都在调用方注入的 bus_lock/bus_unlock 之间完成；锁失败即错误，
 *      不把读错误当成空白。
 *   3) 写入顺序：先置已写标记（仅首次）→ 擦数据扇区 → 按 256 B 页编程 → 读回校验。
 *      任一步失败返回错误（上层 lock_access_flush 返回 ERR_STORE，不报保存成功）。
 *   4) read 只有在「标记扇区与数据区都全 0xFF」时才返回 1（空白）；只要写标记存在，
 *      数据区即使全 FF 或半写也返回 0（内容），由 lock_store_frame 判损坏并 fail-closed。
 */
#include "lock_store_w25q.h"

#include <string.h>

/* 已写标记内容（必须含非 0xFF 字节，确保标记扇区可被识别为已写）。 */
static const uint8_t s_mark_magic[8] =
{
    0x4Cu, 0x57u, 0x53u, 0x31u, 0x00u, 0x00u, 0x00u, 0x00u
};

#define W25Q_SCAN_CHUNK 64u

static int w25q_store_ok(const lock_store_w25q_t *w)
{
    return (w != NULL) && (w->ready != 0u);
}

static int w25q_lock(lock_store_w25q_t *w)
{
    if ((w == NULL) || (w->cfg.bus_lock == NULL) || (w->cfg.bus_unlock == NULL))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    if (w->busy != 0u)
    {
        return LOCK_STORE_W25Q_ERR_BUSY;
    }
    if (w->cfg.bus_lock(w->cfg.lock_ctx) != 0)
    {
        return LOCK_STORE_W25Q_ERR_LOCK;
    }
    w->busy = 1u;
    return LOCK_STORE_W25Q_OK;
}

static void w25q_unlock(lock_store_w25q_t *w)
{
    if ((w != NULL) && (w->busy != 0u))
    {
        if (w->cfg.bus_unlock != NULL)
        {
            w->cfg.bus_unlock(w->cfg.lock_ctx);
        }
        w->busy = 0u;
    }
}

static int w25q_check_jedec(lock_store_w25q_t *w)
{
    uint8_t id[3];

    id[0] = 0u;
    id[1] = 0u;
    id[2] = 0u;
    if (w25q128_read_jedec(w->cfg.bus, w->cfg.bus_ctx, id) != W25Q128_OK)
    {
        return LOCK_STORE_W25Q_ERR_FLASH;
    }
    return LOCK_STORE_W25Q_OK;
}

/* 扫描标记扇区：只要发现任一非 0xFF 字节即判定「曾写入」。 */
static int w25q_marker_dirty(lock_store_w25q_t *w, int *out_dirty)
{
    uint8_t chunk[W25Q_SCAN_CHUNK];
    uint32_t off = 0u;

    *out_dirty = 0;
    while (off < LOCK_STORE_W25Q_SECTOR_SIZE)
    {
        uint32_t n = LOCK_STORE_W25Q_SECTOR_SIZE - off;
        uint32_t i;
        int rc;

        if (n > W25Q_SCAN_CHUNK) { n = W25Q_SCAN_CHUNK; }
        rc = w25q128_read(w->cfg.bus, w->cfg.bus_ctx, w->mark_addr + off,
                          chunk, (uint16_t)n);
        if (rc != W25Q128_OK)
        {
            return LOCK_STORE_W25Q_ERR_FLASH;
        }
        for (i = 0u; i < n; i++)
        {
            if (chunk[i] != 0xFFu)
            {
                *out_dirty = 1;
                return LOCK_STORE_W25Q_OK;
            }
        }
        off += n;
    }
    return LOCK_STORE_W25Q_OK;
}

/* 扫描数据区：复制到 buf（至多 cap），记录最后一个非 0xFF 字节后的长度。 */
static int w25q_data_scan(lock_store_w25q_t *w, uint8_t *buf, uint32_t cap,
                          uint32_t *out_len, int *out_dirty)
{
    uint8_t chunk[W25Q_SCAN_CHUNK];
    uint32_t off = 0u;
    uint32_t last = 0u;
    int dirty = 0;

    while (off < w->capacity)
    {
        uint32_t n = w->capacity - off;
        uint32_t i;
        int rc;

        if (n > W25Q_SCAN_CHUNK) { n = W25Q_SCAN_CHUNK; }
        rc = w25q128_read(w->cfg.bus, w->cfg.bus_ctx, w->data_addr + off,
                          chunk, (uint16_t)n);
        if (rc != W25Q128_OK)
        {
            return LOCK_STORE_W25Q_ERR_FLASH;
        }
        for (i = 0u; i < n; i++)
        {
            if (chunk[i] != 0xFFu)
            {
                dirty = 1;
                last = off + i + 1u;
            }
        }
        if ((buf != NULL) && (off < cap))
        {
            uint32_t copy = n;
            if (copy > (cap - off)) { copy = cap - off; }
            memcpy(&buf[off], chunk, copy);
        }
        off += n;
    }

    *out_dirty = dirty;
    *out_len = last;
    if ((dirty != 0) && (last > cap))
    {
        return LOCK_STORE_W25Q_ERR_CAP; /* 内容超出调用方缓冲：fail-closed */
    }
    return LOCK_STORE_W25Q_OK;
}

/* 写入（调用方已持总线锁）。 */
static int w25q_write_locked(lock_store_w25q_t *w, const uint8_t *buf, uint32_t len)
{
    uint32_t data_sectors;
    uint32_t i;
    uint32_t off;
    int dirty = 0;
    int rc;

    rc = w25q_check_jedec(w);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }

    /* 1) 首次写入前先置标记：之后任何半写/擦除都不得再被当成「空白」。 */
    rc = w25q_marker_dirty(w, &dirty);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    if (dirty == 0)
    {
        rc = w25q128_page_program(w->cfg.bus, w->cfg.bus_ctx, w->mark_addr,
                                  s_mark_magic, (uint16_t)sizeof(s_mark_magic));
        if (rc != W25Q128_OK) { return LOCK_STORE_W25Q_ERR_FLASH; }
        rc = w25q128_verify(w->cfg.bus, w->cfg.bus_ctx, w->mark_addr,
                            s_mark_magic, (uint16_t)sizeof(s_mark_magic));
        if (rc == W25Q128_ERR_VERIFY) { return LOCK_STORE_W25Q_ERR_VERIFY; }
        if (rc != W25Q128_OK) { return LOCK_STORE_W25Q_ERR_FLASH; }
    }

    /* 2) 擦除数据扇区（可能 1 或 2 个）。 */
    data_sectors = w->capacity / LOCK_STORE_W25Q_SECTOR_SIZE;
    for (i = 0u; i < data_sectors; i++)
    {
        rc = w25q128_erase_sector(w->cfg.bus, w->cfg.bus_ctx,
                                  w->data_addr + i * LOCK_STORE_W25Q_SECTOR_SIZE);
        if (rc != W25Q128_OK) { return LOCK_STORE_W25Q_ERR_FLASH; }
    }

    /* 3) 按 256 B 页边界拆分编程；驱动拒绝跨页，适配器不依赖隐式回绕。 */
    off = 0u;
    while (off < len)
    {
        uint32_t page_off = (w->data_addr + off) % W25Q128_PAGE_SIZE;
        uint32_t chunk = W25Q128_PAGE_SIZE - page_off;
        if (chunk > (len - off)) { chunk = len - off; }
        rc = w25q128_page_program(w->cfg.bus, w->cfg.bus_ctx, w->data_addr + off,
                                  &buf[off], (uint16_t)chunk);
        if (rc != W25Q128_OK) { return LOCK_STORE_W25Q_ERR_FLASH; }
        off += chunk;
    }

    /* 4) 写后读回校验：校验失败不得报告成功。len <= capacity <= 8192 < 65536。 */
    rc = w25q128_verify(w->cfg.bus, w->cfg.bus_ctx, w->data_addr, buf, (uint16_t)len);
    if (rc == W25Q128_ERR_VERIFY) { return LOCK_STORE_W25Q_ERR_VERIFY; }
    if (rc != W25Q128_OK) { return LOCK_STORE_W25Q_ERR_FLASH; }
    return LOCK_STORE_W25Q_OK;
}

static int w25q_medium_read(void *ctx, uint8_t *buf, uint32_t cap, uint32_t *out_len)
{
    lock_store_w25q_t *w = (lock_store_w25q_t *)ctx;
    int marker_dirty = 0;
    int data_dirty = 0;
    uint32_t data_len = 0u;
    int rc;

    if (!w25q_store_ok(w) || (buf == NULL) || (cap == 0u))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    rc = w25q_lock(w);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }

    rc = w25q_check_jedec(w);
    if (rc == LOCK_STORE_W25Q_OK)
    {
        rc = w25q_marker_dirty(w, &marker_dirty);
    }
    if (rc == LOCK_STORE_W25Q_OK)
    {
        rc = w25q_data_scan(w, buf, cap, &data_len, &data_dirty);
    }
    w25q_unlock(w);

    if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    if ((marker_dirty == 0) && (data_dirty == 0))
    {
        return 1; /* 标记与数据都全 0xFF：唯一允许判「空白/首启动」的情形 */
    }
    if (data_dirty == 0)
    {
        /* 曾写入（标记非空）但数据区已空：返回 0 长度，由帧层判损坏，绝不装演示。 */
        if (out_len != NULL) { *out_len = 0u; }
        return 0;
    }
    if (out_len != NULL) { *out_len = data_len; }
    return 0;
}

static int w25q_medium_write(void *ctx, const uint8_t *buf, uint32_t len)
{
    lock_store_w25q_t *w = (lock_store_w25q_t *)ctx;
    int rc;

    if (!w25q_store_ok(w) || (buf == NULL) || (len == 0u))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    if (len > w->capacity)
    {
        return LOCK_STORE_W25Q_ERR_CAP; /* 越界保护：不写隔离区之外 */
    }
    rc = w25q_lock(w);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    rc = w25q_write_locked(w, buf, len);
    w25q_unlock(w);
    return (rc == LOCK_STORE_W25Q_OK) ? 0 : rc;
}

int lock_store_w25q_init(lock_store_w25q_t *w, const lock_store_w25q_cfg_t *cfg)
{
    uint32_t span;
    uint32_t reserved_start;
    uint32_t data_sectors;

    if ((w == NULL) || (cfg == NULL))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    memset(w, 0, sizeof(*w));

    if ((cfg->bus == NULL) || (cfg->bus->cs == NULL) || (cfg->bus->transfer == NULL) ||
        (cfg->bus_lock == NULL) || (cfg->bus_unlock == NULL))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    if (w25q128_init(cfg->bus, cfg->bus_ctx) != W25Q128_OK)
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    if (cfg->partition_confirmed == 0u)
    {
        /* 未核实分区：不读不写，也不把任何地址当空白。 */
        return LOCK_STORE_W25Q_ERR_UNCONFIRMED;
    }
    if (((cfg->base_addr % LOCK_STORE_W25Q_SECTOR_SIZE) != 0u) ||
        (cfg->sector_count < LOCK_STORE_W25Q_MIN_SECTORS) ||
        (cfg->sector_count > LOCK_STORE_W25Q_MAX_SECTORS))
    {
        return LOCK_STORE_W25Q_ERR_GEOMETRY;
    }
    span = (uint32_t)cfg->sector_count * LOCK_STORE_W25Q_SECTOR_SIZE;
    if ((cfg->base_addr >= W25Q128_CAPACITY_BYTES) ||
        (span > (W25Q128_CAPACITY_BYTES - cfg->base_addr)))
    {
        return LOCK_STORE_W25Q_ERR_GEOMETRY;
    }
    reserved_start = W25Q128_CAPACITY_BYTES - LOCK_STORE_W25Q_RESERVED_TAIL;
    if ((cfg->base_addr + span) > reserved_start)
    {
        /* 覆盖末尾保留 2 MiB（含 M1 自检/只读复核的 0xFFF000 扇区）。 */
        return LOCK_STORE_W25Q_ERR_OVERLAP;
    }
    data_sectors = (uint32_t)cfg->sector_count - 1u;
    if ((data_sectors * LOCK_STORE_W25Q_SECTOR_SIZE) > (uint32_t)LOCK_STORE_MEDIUM_MAX)
    {
        return LOCK_STORE_W25Q_ERR_GEOMETRY;
    }

    w->cfg = *cfg;
    w->data_addr = cfg->base_addr;
    w->capacity = data_sectors * LOCK_STORE_W25Q_SECTOR_SIZE;
    w->mark_addr = cfg->base_addr + w->capacity;
    w->ready = 1u;
    w->busy = 0u;
    return LOCK_STORE_W25Q_OK;
}

int lock_store_w25q_medium(lock_store_w25q_t *w, lock_store_medium_t *out)
{
    if (!w25q_store_ok(w) || (out == NULL))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    out->read = w25q_medium_read;
    out->write = w25q_medium_write;
    out->capacity = w->capacity;
    out->ctx = w;
    return LOCK_STORE_W25Q_OK;
}

int lock_store_w25q_bind_store(lock_store_w25q_t *w, lock_access_store_t *out)
{
    lock_store_medium_t medium;
    int rc;

    if (out == NULL) { return LOCK_STORE_W25Q_ERR_ARG; }
    rc = lock_store_w25q_medium(w, &medium);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    lock_store_frame_init(&w->frame, &medium);
    lock_store_frame_bind(&w->frame, out);
    return LOCK_STORE_W25Q_OK;
}
#endif /* LOCK_INTEG || LOCK_ACCESS_INTEG || LOCK_ACCESS_HOST_TEST */
