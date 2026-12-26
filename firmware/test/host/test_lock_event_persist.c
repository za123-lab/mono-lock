/*
 * test_lock_event_persist.c —— 事件编号高水位持久化 + 缺口检测 纯 C 主机单测（gcc，无 HAL/RTOS）。
 *
 * 覆盖整改（P0-2 / P1-3）：
 *   - 原子分配并持久化（safe record）：返回编号即已持久化高水位，重启不复用已发布号；
 *   - 已有旧有效帧 + 新写失败 → 重启不复用；首次写失败→重启首启；连续多次失败；
 *   - 半写/CRC 损坏/读失败 → 失败关闭（ERR_FORMAT/ERR_MEDIUM）；
 *   - 编号上限耗尽不回绕；
 *   - 重启后正文丢失的缺口检测：afterId 落在不可回放区间 → CONFLICT，afterId=最新不误报，
 *     afterId=0 按协议重拉，重启后追加事件旧游标仍识别缺口，淘汰缺口，多次重启，回滚未用号不算缺口。
 * 断电模拟一律重建 window + persist 实例，仅保留介质内容。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "lock_event_persist.h"

static int g_checks = 0;
static int g_failures = 0;

/* P0-3 可见性探针：mem_write 首次写（record 的“高水位”持久化）时检查窗口是否已含该事件。 */
static lock_event_window_t *g_probe_win = NULL;
static uint64_t g_probe_id = 0u;
static int g_probe_seen = 0;
static int g_probe_armed = 0;

#define CHECK(cond) \
    do \
    { \
        g_checks++; \
        if (!(cond)) \
        { \
            g_failures++; \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

/* 内存介质：blank=全空；fail_read/fail_write=返回错误；fail_after_write=先写后返回错误(半写)。 */
typedef struct
{
    uint8_t buf[128];
    uint32_t len;
    int blank;
    int fail_read;
    int fail_write;
    int fail_after_write;
    uint32_t writes;
} mem_t;

static int mem_read(void *ctx, uint8_t *out, uint32_t cap, uint32_t *out_len)
{
    mem_t *m = (mem_t *)ctx;

    if (m->fail_read) { return -1; }
    if (m->blank) { return 1; }
    if (m->len > cap) { return -1; }
    memcpy(out, m->buf, m->len);
    if (out_len != NULL) { *out_len = m->len; }
    return 0;
}

static int mem_write(void *ctx, const uint8_t *header, uint32_t header_len,
                     const uint8_t *payload, uint32_t payload_len)
{
    mem_t *m = (mem_t *)ctx;

    if (g_probe_armed)
    {
        if ((g_probe_win != NULL) && (lock_event_window_find(g_probe_win, g_probe_id, NULL) != 0))
        {
            g_probe_seen = 1;
        }
        g_probe_armed = 0;
    }
    if (m->fail_write) { return -1; }
    if (((uint32_t)header_len + payload_len) > sizeof(m->buf)) { return -1; }
    memcpy(m->buf, header, header_len);
    if (payload_len != 0u) { memcpy(m->buf + header_len, payload, payload_len); }
    m->len = (uint32_t)header_len + payload_len;
    m->blank = 0;
    m->writes++;
    if (m->fail_after_write)
    {
        /* 半写：仅落一半 payload 后失败，介质留下截断损坏帧。 */
        m->len = (uint32_t)header_len + (payload_len / 2u);
        return -1;
    }
    return 0;
}

static lock_store_medium_t make_medium(mem_t *m)
{
    lock_store_medium_t md;

    memset(&md, 0, sizeof(md));
    md.read = mem_read;
    md.write = mem_write;
    md.capacity = (uint32_t)sizeof(m->buf);
    md.ctx = m;
    return md;
}

static uint64_t rec(lock_event_persist_t *p)
{
    return lock_event_persist_record(p, 1000u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                     LOCK_EVENT_RESULT_OK, 1u);
}

static uint64_t rec_deny(lock_event_persist_t *p)
{
    return lock_event_persist_record(p, 1000u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                     LOCK_EVENT_RESULT_DENY, 1u);
}

static void test_codec_roundtrip(void)
{
    lock_event_window_state_t st;
    lock_event_window_state_t out;
    uint8_t header[LOCK_EVENT_PERSIST_HEADER];
    uint8_t payload[LOCK_EVENT_PERSIST_PAYLOAD];
    uint8_t frame[LOCK_EVENT_PERSIST_FRAME];

    st.last_id = 42u;
    st.evicted_through = 7u;
    CHECK(lock_event_persist_encode(&st, header, payload) == LOCK_EVENT_PERSIST_OK);
    memcpy(frame, header, LOCK_EVENT_PERSIST_HEADER);
    memcpy(frame + LOCK_EVENT_PERSIST_HEADER, payload, LOCK_EVENT_PERSIST_PAYLOAD);
    CHECK(lock_event_persist_decode(frame, LOCK_EVENT_PERSIST_FRAME, &out) == LOCK_EVENT_PERSIST_OK);
    CHECK(out.last_id == 42u && out.evicted_through == 7u);

    st.last_id = 5u;
    st.evicted_through = 6u;
    CHECK(lock_event_persist_encode(&st, header, payload) == LOCK_EVENT_PERSIST_ERR_ARG);
    printf("[persist] sizeof(persist_t)=%u frame=%u\n",
           (unsigned)sizeof(lock_event_persist_t), (unsigned)LOCK_EVENT_PERSIST_FRAME);
}

/* 正常保存后重新初始化，编号正确延续；退出码 = 返回的 id（0 失败）。 */
static void test_normal_restart_continuity(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    lock_event_window_t b;
    lock_event_persist_t q;
    mem_t m;
    lock_store_medium_t md;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);

    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u);
    CHECK(rec(&p) == 2u);
    CHECK(rec(&p) == 3u);
    CHECK(m.writes == 3u); /* 每次发布写一次高水位 */

    /* 断电重启：仅保留介质内容，重建实例。 */
    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_OK);
    CHECK(b.last_id == 3u);
    CHECK(lock_event_window_count(&b) == 0u); /* 正文不持久化 */
    CHECK(rec(&q) == 4u);
}

/* P0-2 核心：已成功发布 1..4，第 5 号写失败回滚，重启后不得复用 4、应得 5。 */
static void test_published_no_reuse_after_write_fail(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    lock_event_window_t b;
    lock_event_persist_t q;
    mem_t m;
    lock_store_medium_t md;
    uint64_t id;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);

    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u);
    CHECK(rec(&p) == 2u);
    CHECK(rec(&p) == 3u);
    CHECK(rec(&p) == 4u); /* 4 已成功发布并持久化 */
    CHECK(w.last_id == 4u);

    /* 注入写失败：第 5 号分配后持久化失败 → 回滚、不发布，返回 0。 */
    m.fail_write = 1;
    id = rec(&p);
    CHECK(id == 0u);
    CHECK(w.last_id == 4u);          /* 回滚：高水位仍 4 */
    CHECK(lock_event_window_count(&w) == 4u);
    CHECK(p.write_failed == 1u);
    m.fail_write = 0;

    /* 重启：介质仍为 last_id=4 的旧有效帧。 */
    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_OK);
    CHECK(b.last_id == 4u);
    /* 恢复后重新分配：必须 5，绝不复用已发布的 4。 */
    CHECK(rec(&q) == 5u);
}

/* 首次写入失败后重启（介质仍空白，新实例 write_failed=0）→ 首启 NOTFOUND，从 1 开始。 */
static void test_first_write_fail_then_restart(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    lock_event_window_t b;
    lock_event_persist_t q;
    mem_t m;
    lock_store_medium_t md;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);

    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    m.fail_write = 1;
    CHECK(rec(&p) == 0u);
    CHECK(w.last_id == 0u);
    m.fail_write = 0;

    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_NOTFOUND);
    CHECK(b.last_id == 0u);
    CHECK(rec(&q) == 1u);
}

/* 半写（写后返回错误）：介质留下损坏帧 → 重启 restore 失败关闭（ERR_FORMAT，不误判首启）。 */
static void test_half_write_fail_closed(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    lock_event_window_t b;
    lock_event_persist_t q;
    mem_t m;
    lock_store_medium_t md;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);

    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u); /* 正常一帧 */

    m.fail_after_write = 1; /* 下一帧写到一半后失败：介质被部分覆盖且损坏 */
    CHECK(rec(&p) == 0u);
    m.fail_after_write = 0;

    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_ERR_FORMAT);
    CHECK(b.last_id == 0u);
}

/* CRC 损坏 / 介质读失败。 */
static void test_crc_and_read_fail(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    lock_event_window_t b;
    lock_event_persist_t q;
    mem_t m;
    lock_store_medium_t md;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);
    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u);

    m.buf[LOCK_EVENT_PERSIST_HEADER] ^= 0xFFu; /* 篡改 payload -> CRC 不符 */
    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_ERR_FORMAT);

    m.fail_read = 1;
    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_ERR_MEDIUM);
}

/* 连续多次保存失败及重启：高水位稳定停在最后一次成功值。 */
static void test_multi_fail_and_restart(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    lock_event_window_t b;
    lock_event_persist_t q;
    mem_t m;
    lock_store_medium_t md;
    int i;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);
    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u);
    CHECK(rec(&p) == 2u);

    m.fail_write = 1;
    for (i = 0; i < 5; i++)
    {
        CHECK(rec(&p) == 0u);
        CHECK(w.last_id == 2u);
    }
    m.fail_write = 0;

    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_OK);
    CHECK(b.last_id == 2u);
    CHECK(rec(&q) == 3u);
}

/* 编号上限：到 2^53-1 后不再分配、不回绕。 */
static void test_id_max(void)
{
    lock_event_window_t b;
    lock_event_persist_t q;
    lock_event_window_state_t st;
    uint8_t header[LOCK_EVENT_PERSIST_HEADER];
    uint8_t payload[LOCK_EVENT_PERSIST_PAYLOAD];
    mem_t m;
    lock_store_medium_t md;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);
    /* 手工构造一个 last_id=ID_MAX 的有效帧。 */
    st.last_id = LOCK_EVENT_ID_MAX;
    st.evicted_through = 0u;
    CHECK(lock_event_persist_encode(&st, header, payload) == LOCK_EVENT_PERSIST_OK);
    memcpy(m.buf, header, LOCK_EVENT_PERSIST_HEADER);
    memcpy(m.buf + LOCK_EVENT_PERSIST_HEADER, payload, LOCK_EVENT_PERSIST_PAYLOAD);
    m.len = LOCK_EVENT_PERSIST_FRAME;
    m.blank = 0;

    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_OK);
    CHECK(b.last_id == LOCK_EVENT_ID_MAX);
    CHECK(rec(&q) == 0u);
}

/* P1-3：重启后正文丢失，按实际可回放范围识别缺口。 */
static void test_restart_lost_gap(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    lock_event_window_t b;
    lock_event_persist_t q;
    mem_t m;
    lock_store_medium_t md;
    lock_event_sync_plan_t plan;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);
    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u);
    CHECK(rec(&p) == 2u);
    CHECK(rec(&p) == 3u);

    /* 重启：正文窗口空，last=3。 */
    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_OK);
    CHECK(b.last_id == 3u && lock_event_window_count(&b) == 0u);

    /* afterId=1：2、3 正文已丢失 -> CONFLICT 缺口 2..3。 */
    CHECK(lock_event_window_sync_plan(&b, 1u, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.gap_from == 2u && plan.gap_to == 3u);
    /* afterId=3（已到最新）：不误报。 */
    CHECK(lock_event_window_sync_plan(&b, 3u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.count == 0u);
    /* afterId=0：按协议重拉（空窗口 0 条）。 */
    CHECK(lock_event_window_sync_plan(&b, 0u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.count == 0u);

    /* 重启后新增 4、5：旧游标 1 仍识别历史缺口 2..3，最新 afterId=5 不误报。 */
    CHECK(rec(&q) == 4u);
    CHECK(rec(&q) == 5u);
    CHECK(lock_event_window_sync_plan(&b, 1u, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.gap_from == 2u && plan.gap_to == 3u);
    CHECK(lock_event_window_sync_plan(&b, 5u, &plan) == LOCK_EVENT_OK);
    CHECK(lock_event_window_sync_plan(&b, 3u, &plan) == LOCK_EVENT_OK); /* 4、5 可回放 */
}

/* 回滚未发布的号不构成缺口：发布 1..3，4 号写失败回滚，重启后 afterId=3 不误报缺口。 */
static void test_rollback_unused_not_gap(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    lock_event_window_t b;
    lock_event_persist_t q;
    mem_t m;
    lock_store_medium_t md;
    lock_event_sync_plan_t plan;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);
    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u);
    CHECK(rec(&p) == 2u);
    CHECK(rec(&p) == 3u);
    m.fail_write = 1;
    CHECK(rec(&p) == 0u); /* 4 号回滚，未发布、未持久化 */
    m.fail_write = 0;

    lock_event_window_init(&b);
    lock_event_persist_init(&q, &md);
    lock_event_persist_bind_window(&q, &b);
    CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_OK);
    CHECK(b.last_id == 3u);
    /* 4 号从未发布 -> afterId=3 无缺口。 */
    CHECK(lock_event_window_sync_plan(&b, 3u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.count == 0u);
    /* afterId=2：仅 3 号正文丢失 -> 缺口 3..3。 */
    CHECK(lock_event_window_sync_plan(&b, 2u, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.gap_from == 3u && plan.gap_to == 3u);
}

/* 正常滚动淘汰后的缺口检测（窗口非空）。 */
static void test_eviction_gap_still_detected(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    mem_t m;
    lock_store_medium_t md;
    lock_event_sync_plan_t plan;
    int i;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);
    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    for (i = 0; i < 69; i++)
    {
        CHECK(rec_deny(&p) == (uint64_t)(i + 1));
    }
    CHECK(w.last_id == 69u && w.evicted_through == 5u);
    CHECK(lock_event_window_sync_plan(&w, 2u, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.gap_from == 3u && plan.gap_to == 5u);
    CHECK(lock_event_window_sync_plan(&w, 5u, &plan) == LOCK_EVENT_OK);
}

/* 连续多次重启后的缺口判断保持稳定。 */
static void test_multi_restart_gap(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    mem_t m;
    lock_store_medium_t md;
    lock_event_sync_plan_t plan;
    int round;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);
    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u);
    CHECK(rec(&p) == 2u);
    CHECK(rec(&p) == 3u);

    for (round = 0; round < 3; round++)
    {
        lock_event_window_t b;
        lock_event_persist_t q;

        lock_event_window_init(&b);
        lock_event_persist_init(&q, &md);
        lock_event_persist_bind_window(&q, &b);
        CHECK(lock_event_persist_restore(&q, &b) == LOCK_EVENT_PERSIST_OK);
        CHECK(b.last_id == (uint64_t)(3 + round));
        CHECK(lock_event_window_sync_plan(&b, 1u, &plan) == LOCK_EVENT_CONFLICT);
        CHECK(plan.gap_from == 2u && plan.gap_to == (uint64_t)(3 + round));
        /* 每次重启后新增一条，模拟运行再断电。 */
        CHECK(rec(&q) == (uint64_t)(4 + round));
    }
}

/* 原有无存储介质测试（回归保留）：未注入介质时 save/restore 拒绝，RAM 口径正确。 */
static void test_no_medium(void)
{
    lock_event_persist_t p;
    lock_event_window_t w;

    lock_event_persist_init(&p, NULL);
    CHECK(p.has_medium == 0u);
    lock_event_window_init(&w);
    CHECK(lock_event_persist_save(&p, &w) == LOCK_EVENT_PERSIST_ERR_ARG);
    CHECK(lock_event_persist_restore(&p, &w) == LOCK_EVENT_PERSIST_ERR_ARG);
    CHECK(lock_event_persist_ram_bytes() == (uint32_t)sizeof(lock_event_persist_t));
}

/* P0-3：record 首次持久化写期间，事件不得已可被 sync/peek 读到（读写隔离）。 */
static void test_no_visibility_before_persist(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    mem_t m;
    lock_store_medium_t md;

    memset(&m, 0, sizeof(m));
    m.blank = 1;
    md = make_medium(&m);
    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    lock_event_persist_bind_window(&p, &w);
    CHECK(rec(&p) == 1u);
    CHECK(rec(&p) == 2u);
    CHECK(rec(&p) == 3u);

    /* 写 4 期间（首次持久化写）事件 4 尚未入窗：探针不得看到 4。 */
    g_probe_win = &w; g_probe_id = 4u; g_probe_seen = 0; g_probe_armed = 1;
    CHECK(rec(&p) == 4u);
    CHECK(g_probe_armed == 0);
    CHECK(g_probe_seen == 0);
    CHECK(lock_event_window_find(&w, 4u, NULL) == 1); /* 写成功后可见且已持久 */

    /* 写 5 介质失败：全程不可见，窗口仍无 5，高水位仍 4。 */
    m.fail_write = 1;
    g_probe_win = &w; g_probe_id = 5u; g_probe_seen = 0; g_probe_armed = 1;
    CHECK(rec(&p) == 0u);
    CHECK(g_probe_seen == 0);
    CHECK(lock_event_window_find(&w, 5u, NULL) == 0);
    CHECK(w.last_id == 4u);
    m.fail_write = 0;
}

int main(void)
{
    test_codec_roundtrip();
    test_normal_restart_continuity();
    test_published_no_reuse_after_write_fail();
    test_first_write_fail_then_restart();
    test_half_write_fail_closed();
    test_crc_and_read_fail();
    test_multi_fail_and_restart();
    test_id_max();
    test_restart_lost_gap();
    test_rollback_unused_not_gap();
    test_eviction_gap_still_detected();
    test_multi_restart_gap();
    test_no_medium();
    test_no_visibility_before_persist();

    printf("[persist] %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
