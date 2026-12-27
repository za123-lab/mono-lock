#if defined(LOCK_INTEG) || defined(LOCK_ACCESS_INTEG) || defined(LOCK_ACCESS_HOST_TEST)
/*
 * lock_store_w25q.c — 人员凭据快照的 W25Q128 隔离区存储适配器实现。
 * 默认构建不定义启用宏 → 空翻译单元，不改变默认镜像（01 Keil 集成隔离）。
 * 说明与边界见 lock_store_w25q.h。纯 C，无 HAL/RTOS/动态分配。
 *
 * 关键不变量：
 *   1) 未确认分区（partition_confirmed=0）或几何非法：init 失败，绝不访问 Flash。
 *   2) 所有 Flash 事务经注入的 lock_store_w25q_io_t（已协调 SPI1 访问路径）完成；
 *      适配器不跨回调持有总线，也不把读错误当成空白。
 *   3) 写入顺序：先置已写标记（仅首次）→ 擦数据扇区 → 按 256 B 页编程并校验载荷 → 写帧头 →
 *      读回校验。任一步失败返回错误（上层 lock_access_flush 返回 ERR_STORE，不报保存成功）。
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

static int w25q_check_jedec(const lock_store_w25q_t *w)
{
    uint8_t id[3];
    int rc;

    id[0] = 0u;
    id[1] = 0u;
    id[2] = 0u;
    rc = w->cfg.io->jedec(w->cfg.io->ctx, id);
    if (rc != 0)
    {
        return LOCK_STORE_W25Q_ERR_FLASH;
    }
    if ((id[0] != 0xEFu) || (id[1] != 0x40u) || (id[2] != 0x18u))
    {
        return LOCK_STORE_W25Q_ERR_FLASH; /* 不是 W25Q128JV：拒绝读写 */
    }
    return LOCK_STORE_W25Q_OK;
}

/* 扫描标记扇区：只要发现任一非 0xFF 字节即判定「曾写入」。 */
static int w25q_marker_dirty(const lock_store_w25q_t *w, int *out_dirty)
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
        rc = w->cfg.io->read(w->cfg.io->ctx, w->mark_addr + off, chunk, (uint16_t)n);
        if (rc != 0)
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
static int w25q_data_scan(const lock_store_w25q_t *w, uint8_t *buf, uint32_t cap,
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
        rc = w->cfg.io->read(w->cfg.io->ctx, w->data_addr + off, chunk, (uint16_t)n);
        if (rc != 0)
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

/* 按 256 B 页边界拆分编程一段数据；驱动拒绝跨页，适配器不依赖隐式回绕。 */
static int w25q_program_seg(const lock_store_w25q_t *w, uint32_t addr,
                            const uint8_t *data, uint32_t len)
{
    uint32_t off = 0u;

    while (off < len)
    {
        uint32_t page_off = (addr + off) % W25Q128_PAGE_SIZE;
        uint32_t chunk = W25Q128_PAGE_SIZE - page_off;
        int rc;

        if (chunk > (len - off)) { chunk = len - off; }
        rc = w->cfg.io->page_program(w->cfg.io->ctx, addr + off, &data[off], (uint16_t)chunk);
        if (rc != 0)
        {
            return LOCK_STORE_W25Q_ERR_FLASH;
        }
        off += chunk;
    }
    return LOCK_STORE_W25Q_OK;
}

/* 写后读回校验一段数据（64 B 分块，常数级栈）。 */
static int w25q_verify_seg(const lock_store_w25q_t *w, uint32_t addr,
                           const uint8_t *data, uint32_t len)
{
    uint8_t chunk[W25Q_SCAN_CHUNK];
    uint32_t off = 0u;

    while (off < len)
    {
        uint32_t n = len - off;
        int rc;

        if (n > W25Q_SCAN_CHUNK) { n = W25Q_SCAN_CHUNK; }
        rc = w->cfg.io->read(w->cfg.io->ctx, addr + off, chunk, (uint16_t)n);
        if (rc != 0)
        {
            return LOCK_STORE_W25Q_ERR_FLASH;
        }
        if (memcmp(chunk, &data[off], n) != 0)
        {
            return LOCK_STORE_W25Q_ERR_VERIFY;
        }
        off += n;
    }
    return LOCK_STORE_W25Q_OK;
}

/* 写入（两段式：帧头 + 载荷；调用方已做容量/重入校验）。 */
static int w25q_write_frame(lock_store_w25q_t *w, const uint8_t *head, uint32_t head_len,
                            const uint8_t *body, uint32_t body_len)
{
    uint32_t data_sectors;
    uint32_t i;
    int dirty = 0;
    int rc;

    rc = w25q_check_jedec(w);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }

    /* 1) 首次写入前先置标记：之后任何半写/擦除都不得再被当成「空白」。 */
    rc = w25q_marker_dirty(w, &dirty);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    if (dirty == 0)
    {
        rc = w->cfg.io->page_program(w->cfg.io->ctx, w->mark_addr,
                                     s_mark_magic, (uint16_t)sizeof(s_mark_magic));
        if (rc != 0) { return LOCK_STORE_W25Q_ERR_FLASH; }
        rc = w25q_verify_seg(w, w->mark_addr, s_mark_magic, (uint32_t)sizeof(s_mark_magic));
        if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    }

    /* 2) 擦除数据扇区。 */
    data_sectors = w->capacity / LOCK_STORE_W25Q_SECTOR_SIZE;
    for (i = 0u; i < data_sectors; i++)
    {
        rc = w->cfg.io->erase_sector(w->cfg.io->ctx,
                                     w->data_addr + i * LOCK_STORE_W25Q_SECTOR_SIZE);
        if (rc != 0) { return LOCK_STORE_W25Q_ERR_FLASH; }
    }

    /* 3) 先逐页写载荷并读回，失败时帧头保持擦除态，不发布新授权。 */
    rc = w25q_program_seg(w, w->data_addr + head_len, body, body_len);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    rc = w25q_verify_seg(w, w->data_addr + head_len, body, body_len);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }

    /* 4) 最后提交原格式帧头，读回一致才报告成功。 */
    rc = w25q_program_seg(w, w->data_addr, head, head_len);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    return w25q_verify_seg(w, w->data_addr, head, head_len);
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
    if (w->busy != 0u)
    {
        return LOCK_STORE_W25Q_ERR_BUSY;
    }
    w->busy = 1u;

    rc = w25q_check_jedec(w);
    if (rc == LOCK_STORE_W25Q_OK)
    {
        rc = w25q_marker_dirty(w, &marker_dirty);
    }
    if (rc == LOCK_STORE_W25Q_OK)
    {
        rc = w25q_data_scan(w, buf, cap, &data_len, &data_dirty);
    }
    w->busy = 0u;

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

static int w25q_medium_write(void *ctx, const uint8_t *head, uint32_t head_len,
                             const uint8_t *body, uint32_t body_len)
{
    lock_store_w25q_t *w = (lock_store_w25q_t *)ctx;
    uint32_t total;
    int rc;

    if (!w25q_store_ok(w))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    if (((head == NULL) && (head_len != 0u)) || ((body == NULL) && (body_len != 0u)))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    total = head_len + body_len;
    if ((total == 0u) || (total > w->capacity))
    {
        return LOCK_STORE_W25Q_ERR_CAP; /* 越界保护：不写隔离区之外 */
    }
    if (w->busy != 0u)
    {
        return LOCK_STORE_W25Q_ERR_BUSY;
    }
    w->busy = 1u;
    rc = w25q_write_frame(w, head, head_len, body, body_len);
    w->busy = 0u;
    return (rc == LOCK_STORE_W25Q_OK) ? 0 : rc;
}

int lock_store_w25q_init(lock_store_w25q_t *w, const lock_store_w25q_cfg_t *cfg)
{
    uint32_t span;
    uint32_t allowed_start;
    uint32_t reserved_start;

    if ((w == NULL) || (cfg == NULL))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    memset(w, 0, sizeof(*w));

    if ((cfg->io == NULL) || (cfg->io->jedec == NULL) || (cfg->io->read == NULL) ||
        (cfg->io->erase_sector == NULL) || (cfg->io->page_program == NULL))
    {
        return LOCK_STORE_W25Q_ERR_ARG;
    }
    if (cfg->partition_confirmed == 0u)
    {
        /* 未核实分区：不读不写，也不把任何地址当空白。 */
        return LOCK_STORE_W25Q_ERR_UNCONFIRMED;
    }
    if (((cfg->base_addr % LOCK_STORE_W25Q_SECTOR_SIZE) != 0u) ||
        (cfg->sector_count != LOCK_STORE_W25Q_SECTOR_COUNT))
    {
        return LOCK_STORE_W25Q_ERR_GEOMETRY;
    }
    span = (uint32_t)cfg->sector_count * LOCK_STORE_W25Q_SECTOR_SIZE;
    if ((cfg->base_addr >= W25Q128_CAPACITY_BYTES) ||
        (span > (W25Q128_CAPACITY_BYTES - cfg->base_addr)))
    {
        return LOCK_STORE_W25Q_ERR_GEOMETRY;
    }
    allowed_start = LOCK_STORE_W25Q_RESERVED_HEAD;
    reserved_start = W25Q128_CAPACITY_BYTES - LOCK_STORE_W25Q_RESERVED_TAIL;
    if ((cfg->base_addr < allowed_start) || ((cfg->base_addr + span) > reserved_start))
    {
        /* 覆盖前 1 MiB 事件环预算或末尾 2 MiB 保留区（含 M1 自检 0xFFF000 扇区）。 */
        return LOCK_STORE_W25Q_ERR_OVERLAP;
    }
    if ((LOCK_STORE_W25Q_CAPACITY > (uint32_t)LOCK_STORE_MEDIUM_MAX))
    {
        return LOCK_STORE_W25Q_ERR_GEOMETRY;
    }

    w->cfg = *cfg;
    w->data_addr = cfg->base_addr;
    w->capacity = LOCK_STORE_W25Q_CAPACITY;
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
