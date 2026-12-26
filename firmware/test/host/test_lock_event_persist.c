/*
 * test_lock_event_persist.c —— 事件编号高水位持久化纯 C 主机单元测试（gcc，无 HAL/RTOS）。
 *
 * 覆盖（仅本轮新增，不重复既有事件窗口用例）：
 *   - 帧编码/解码往返（含跨 2^32 的大事件号）、非法状态拒绝；
 *   - 重启后事件号连续性：保存 last_id 后新窗口恢复，record 从 last_id+1 继续、不复用；
 *   - 淘汰水位恢复：恢复 evicted_through 后 sync_plan 仍能识别游标缺口；
 *   - CRC 篡改 → decode/restore 失败（格式错误）；
 *   - 空白介质 → NOTFOUND；写失败后空白 → 失败关闭（ERR_FORMAT，不静默从 0 开始）；
 *   - 未注入介质 / RAM 口径。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "lock_event_persist.h"

static int g_checks = 0;
static int g_failures = 0;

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

/* 内存介质：模拟一个小存储槽；blank=1 表示全空白，fail_read/fail_write 注入错误。 */
typedef struct
{
    uint8_t buf[128];
    uint32_t len;
    int blank;
    int fail_read;
    int fail_write;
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

    if (m->fail_write) { return -1; }
    if (((uint32_t)header_len + payload_len) > sizeof(m->buf)) { return -1; }
    memcpy(m->buf, header, header_len);
    if (payload_len != 0u) { memcpy(m->buf + header_len, payload, payload_len); }
    m->len = (uint32_t)header_len + payload_len;
    m->blank = 0;
    m->writes++;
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
    CHECK(out.last_id == 42u);
    CHECK(out.evicted_through == 7u);

    /* 跨 2^32 的大事件号（2^53-1 上限）无损。 */
    st.last_id = LOCK_EVENT_ID_MAX;
    st.evicted_through = 0u;
    CHECK(lock_event_persist_encode(&st, header, payload) == LOCK_EVENT_PERSIST_OK);
    memcpy(frame, header, LOCK_EVENT_PERSIST_HEADER);
    memcpy(frame + LOCK_EVENT_PERSIST_HEADER, payload, LOCK_EVENT_PERSIST_PAYLOAD);
    CHECK(lock_event_persist_decode(frame, LOCK_EVENT_PERSIST_FRAME, &out) == LOCK_EVENT_PERSIST_OK);
    CHECK(out.last_id == LOCK_EVENT_ID_MAX);

    /* 非法状态：evicted_through > last_id 拒绝编码。 */
    st.last_id = 5u;
    st.evicted_through = 6u;
    CHECK(lock_event_persist_encode(&st, header, payload) == LOCK_EVENT_PERSIST_ERR_ARG);
}

static void test_restart_continuity(void)
{
    lock_event_window_t w1;
    lock_event_window_t w2;
    lock_event_persist_t p;
    lock_event_persist_t p2;
    mem_t mem;
    lock_store_medium_t md;
    uint64_t id;

    memset(&mem, 0, sizeof(mem));
    mem.blank = 1;
    md = make_medium(&mem);

    lock_event_window_init(&w1);
    id = lock_event_window_record(&w1, 1000u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                  LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id == 1u);
    id = lock_event_window_record(&w1, 1001u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                  LOCK_EVENT_RESULT_DENY, 1u);
    CHECK(id == 2u);
    id = lock_event_window_record(&w1, 1002u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                  LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id == 3u);

    lock_event_persist_init(&p, &md);
    CHECK(p.has_medium == 1u);
    CHECK(lock_event_persist_save(&p, &w1) == LOCK_EVENT_PERSIST_OK);
    CHECK(mem.writes == 1u);

    /* 模拟断电重启：新窗口 + 新 persist 实例，同一介质。 */
    lock_event_window_init(&w2);
    lock_event_persist_init(&p2, &md);
    CHECK(lock_event_persist_restore(&p2, &w2) == LOCK_EVENT_PERSIST_OK);
    CHECK(w2.last_id == 3u);
    CHECK(lock_event_window_count(&w2) == 0u); /* 正文不持久化：窗口清空 */

    /* 重启后继续：事件号从 last_id+1 递增，旧号不复用。 */
    id = lock_event_window_record(&w2, 2000u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                  LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id == 4u);
    id = lock_event_window_record(&w2, 2001u, LOCK_EVENT_METHOD_CARD, 0u, 0x11223344u,
                                  LOCK_EVENT_RESULT_DENY, 1u);
    CHECK(id == 5u);
}

static void test_evicted_restore_gap(void)
{
    lock_event_window_t w1;
    lock_event_window_t w2;
    lock_event_persist_t p;
    lock_event_persist_t p2;
    mem_t mem;
    lock_store_medium_t md;
    lock_event_sync_plan_t plan;
    uint32_t count = 999u;
    int i;

    memset(&mem, 0, sizeof(mem));
    mem.blank = 1;
    md = make_medium(&mem);

    lock_event_window_init(&w1);
    for (i = 0; i < 69; i++)
    {
        CHECK(lock_event_window_record(&w1, (uint64_t)(1000 + i), LOCK_EVENT_METHOD_PIN,
                                       0u, 0u, LOCK_EVENT_RESULT_DENY, 1u) != 0u);
    }
    CHECK(w1.last_id == 69u);
    CHECK(w1.evicted_through == 5u);
    CHECK(lock_event_window_count(&w1) == LOCK_EVENT_WINDOW_CAPACITY);

    lock_event_persist_init(&p, &md);
    CHECK(lock_event_persist_save(&p, &w1) == LOCK_EVENT_PERSIST_OK);

    lock_event_window_init(&w2);
    lock_event_persist_init(&p2, &md);
    CHECK(lock_event_persist_restore(&p2, &w2) == LOCK_EVENT_PERSIST_OK);
    CHECK(w2.last_id == 69u);
    CHECK(w2.evicted_through == 5u);

    /* 恢复后仍能识别游标缺口（afterId=2 早于已淘汰 5）→ CONFLICT gap 3..5。 */
    CHECK(lock_event_window_sync_plan(&w2, 2u, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.gap_from == 3u);
    CHECK(plan.gap_to == 5u);
    /* 正文不持久化：恢复后窗口空，from 0 重拉暂无待发（正文需由设备实时重放）。 */
    CHECK(lock_event_window_sync_begin(&w2, 0u, &count) == LOCK_EVENT_OK);
    CHECK(count == 0u);
}

static void test_crc_corruption(void)
{
    lock_event_window_t w1;
    lock_event_window_t w2;
    lock_event_persist_t p;
    lock_event_persist_t p2;
    mem_t mem;
    lock_store_medium_t md;

    memset(&mem, 0, sizeof(mem));
    mem.blank = 1;
    md = make_medium(&mem);

    lock_event_window_init(&w1);
    CHECK(lock_event_window_record(&w1, 1000u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 1u);
    lock_event_persist_init(&p, &md);
    CHECK(lock_event_persist_save(&p, &w1) == LOCK_EVENT_PERSIST_OK);

    /* 篡改 payload 一个字节 → CRC 不符。 */
    mem.buf[LOCK_EVENT_PERSIST_HEADER] ^= 0xFFu;
    lock_event_window_init(&w2);
    lock_event_persist_init(&p2, &md);
    CHECK(lock_event_persist_restore(&p2, &w2) == LOCK_EVENT_PERSIST_ERR_FORMAT);
    CHECK(w2.last_id == 0u); /* 未修改窗口 */
}

static void test_blank_and_write_failed(void)
{
    lock_event_window_t w;
    lock_event_persist_t p;
    mem_t mem;
    lock_store_medium_t md;

    memset(&mem, 0, sizeof(mem));
    mem.blank = 1;
    md = make_medium(&mem);

    lock_event_window_init(&w);
    lock_event_persist_init(&p, &md);
    CHECK(lock_event_persist_restore(&p, &w) == LOCK_EVENT_PERSIST_NOTFOUND);
    CHECK(w.last_id == 0u);

    /* 写失败后：即使介质空白也不得误判 NOTFOUND（避免从 0 重分配复用旧号）。 */
    CHECK(lock_event_window_record(&w, 1000u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 1u);
    mem.fail_write = 1;
    CHECK(lock_event_persist_save(&p, &w) == LOCK_EVENT_PERSIST_ERR_WRITE);
    CHECK(p.write_failed == 1u);
    mem.fail_write = 0;
    mem.blank = 1;
    {
        lock_event_window_t w3;

        lock_event_window_init(&w3);
        CHECK(lock_event_persist_restore(&p, &w3) == LOCK_EVENT_PERSIST_ERR_FORMAT);
        CHECK(w3.last_id == 0u);
    }
}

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
    printf("[persist] sizeof(lock_event_persist_t)=%u frame=%u\n",
           (unsigned)sizeof(lock_event_persist_t), (unsigned)LOCK_EVENT_PERSIST_FRAME);
}

int main(void)
{
    test_codec_roundtrip();
    test_restart_continuity();
    test_evicted_restore_gap();
    test_crc_corruption();
    test_blank_and_write_failed();
    test_no_medium();

    printf("[persist] %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
