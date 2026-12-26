/*
 * test_lock_event_window.c —— 离线事件窗口纯 C 主机单元测试（gcc，无 HAL/RTOS）。
 *
 * 覆盖：容量/RAM 核算、字段脱敏保存、同毫秒不同编号、事件号严格递增与跳号、
 * 淘汰后游标 CONFLICT/缺口记录、afterId=0 重拉保留窗口、数字 personId 传输 JSON
 * 与独立展示日志、4/7/10 字节 UID（其他长度明确拒绝不截断）、指纹页 0 与越界、
 * 非法可信度/结果拒绝、64 位事件号跨 2^32、正常重启高水位恢复不复用旧号。
 * 真实 C→Node→TCP 联调见 server/test/sim-sync-c-bridge.test.js。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>

#include "lock_event_window.h"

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

static void test_ram_accounting(void)
{
    lock_event_window_t w;

    printf("[D-RAM] sizeof(lock_event_t)=%u, sizeof(lock_event_window_t)=%u, "
           "api=%u, capacity=%u\n",
           (unsigned)sizeof(lock_event_t), (unsigned)sizeof(lock_event_window_t),
           (unsigned)lock_event_window_ram_bytes(), LOCK_EVENT_WINDOW_CAPACITY);
    CHECK(sizeof(lock_event_t) == 40u);
    CHECK(sizeof(lock_event_t) <= 40u);
    CHECK(sizeof(lock_event_window_t) <= 2688u);
    CHECK(lock_event_window_ram_bytes() == (uint32_t)sizeof(lock_event_window_t));
    CHECK(sizeof(lock_event_window_t) == 2624u);
    CHECK(sizeof(w.entries) == LOCK_EVENT_WINDOW_CAPACITY * sizeof(lock_event_t));
}

static void test_basic_and_transport_json(void)
{
    lock_event_window_t w;
    lock_event_window_t uninit;
    lock_event_t ev;
    lock_event_t out;
    lock_event_gap_info_t gap;
    char json[320];
    char disp[256];
    uint64_t id1;
    uint64_t id2;
    int n;

    memset(&uninit, 0, sizeof(uninit));
    CHECK(lock_event_window_add(&uninit, 1u, 1000u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_ARG);
    CHECK(lock_event_window_record(NULL, 1000u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 0u);

    lock_event_window_init(&w);
    CHECK(lock_event_window_count(&w) == 0u);
    CHECK(lock_event_window_sync_begin(&w, 0u, NULL) == LOCK_EVENT_OK);

    /* 虚构指纹成功事件：编号自动分配，原始发生时间原样保留，人员仅存编号。 */
    id1 = lock_event_window_record(&w, 1700000000123ULL, LOCK_EVENT_METHOD_FP,
                                   100u, 3u, LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id1 == 1u);
    /* 同一毫秒内的拒绝事件：编号不同必须都保留。 */
    id2 = lock_event_window_record(&w, 1700000000123ULL, LOCK_EVENT_METHOD_PIN,
                                   0u, 0u, LOCK_EVENT_RESULT_DENY, 1u);
    CHECK(id2 == 2u);
    CHECK(lock_event_window_count(&w) == 2u);

    CHECK(lock_event_window_find(&w, 1u, &out) == 1);
    CHECK(out.id == 1u);
    CHECK(out.occurred_ms == 1700000000123ULL);
    CHECK(out.method == LOCK_EVENT_METHOD_FP);
    CHECK(out.person_id == 100u);
    CHECK(out.credential_ref == 3u);
    CHECK(out.result == LOCK_EVENT_RESULT_OK);
    CHECK(out.time_trusted == 1u);
    CHECK(out.uid_len == 0u);

    /* 同毫秒不同编号两条都在，不能用时间戳去重。 */
    CHECK(lock_event_window_find(&w, 2u, &out) == 1);
    CHECK(out.occurred_ms == 1700000000123ULL);
    CHECK(out.result == LOCK_EVENT_RESULT_DENY);
    CHECK(lock_event_window_peek_at(&w, 0u, &ev) == 0 && ev.id == 1u);
    CHECK(lock_event_window_peek_at(&w, 1u, &ev) == 0 && ev.id == 2u);
    CHECK(lock_event_window_peek_at(&w, 2u, &ev) == -1);

    /* 内部传输 JSON：数字 personId、显式 kind/result、F 页号（含 0 合法）。 */
    n = lock_event_window_format_event(&ev, json, sizeof(json));
    CHECK(n > 0 && (size_t)n == strlen(json));
    CHECK(strstr(json, "\"kind\":\"DENY\"") != NULL);
    CHECK(strstr(json, "\"method\":\"P\"") != NULL);
    CHECK(strstr(json, "\"result\":\"deny\"") != NULL);
    CHECK(strstr(json, "\"personId\":0") != NULL);
    CHECK(strstr(json, "\"timeTrusted\":1") != NULL);
    CHECK(strstr(json, "credentialRef") == NULL);
    CHECK(strstr(json, "u#") == NULL);
    CHECK(strstr(json, "123456") == NULL);
    CHECK(strstr(json, "张三") == NULL);
    CHECK(strstr(json, "template") == NULL);
    CHECK(lock_event_window_format_event(&ev, json, 8u) == -1);

    CHECK(lock_event_window_find(&w, 1u, &ev) == 1);
    n = lock_event_window_format_event(&ev, json, sizeof(json));
    CHECK(n > 0);
    CHECK(strstr(json, "\"id\":1") != NULL);
    CHECK(strstr(json, "\"occurredMs\":1700000000123") != NULL);
    CHECK(strstr(json, "\"kind\":\"UNLOCK\"") != NULL);
    CHECK(strstr(json, "\"method\":\"F\"") != NULL);
    CHECK(strstr(json, "\"result\":\"ok\"") != NULL);
    CHECK(strstr(json, "\"personId\":100") != NULL);
    CHECK(strstr(json, "\"credentialRef\":3") != NULL);
    CHECK(strstr(json, "\"person\":") == NULL);

    /* 展示日志独立格式：u#100 / --，不含页号/UID。 */
    n = lock_event_window_format_display(&ev, disp, sizeof(disp));
    CHECK(n > 0 && strstr(disp, "\"person\":\"u#100\"") != NULL);
    CHECK(strstr(disp, "credentialRef") == NULL);
    CHECK(strstr(disp, "uid") == NULL);
    CHECK(lock_event_window_find(&w, 2u, &ev) == 1);
    CHECK(lock_event_window_format_display(&ev, disp, sizeof(disp)) > 0);
    CHECK(strstr(disp, "\"person\":\"--\"") != NULL);

    lock_event_window_gap_info(&w, &gap);
    CHECK(gap.retained_count == 2u && gap.evicted_count == 0u && gap.conflict_count == 0u);
    CHECK(lock_event_window_method_char(LOCK_EVENT_METHOD_PIN) == 'P');
    CHECK(lock_event_window_method_char(LOCK_EVENT_METHOD_CARD) == 'R');
    CHECK(lock_event_window_method_char(LOCK_EVENT_METHOD_FP) == 'F');
    CHECK(lock_event_window_method_char(LOCK_EVENT_METHOD_REMOTE) == 'U');
    CHECK(lock_event_window_method_char(LOCK_EVENT_METHOD_TEMP) == 'T');
    CHECK(lock_event_window_method_char(99u) == '?');
    CHECK(lock_event_window_method_from_char('P') == LOCK_EVENT_METHOD_PIN);
    CHECK(lock_event_window_method_from_char('R') == LOCK_EVENT_METHOD_CARD);
    CHECK(lock_event_window_method_from_char('F') == LOCK_EVENT_METHOD_FP);
    CHECK(lock_event_window_method_from_char('U') == LOCK_EVENT_METHOD_REMOTE);
    CHECK(lock_event_window_method_from_char('T') == LOCK_EVENT_METHOD_TEMP);
    CHECK(lock_event_window_method_from_char('X') == 0xFFu);
}

static void test_uid_lengths_and_reject_truncation(void)
{
    static const uint8_t uid4[4] = { 0x01, 0x02, 0x03, 0x04 };
    static const uint8_t uid7[7] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07 };
    static const uint8_t uid10[10] = { 0x11, 0x22, 0x33, 0x44, 0x55,
                                       0x66, 0x77, 0x88, 0x99, 0xAA };
    static const uint8_t uid5[5] = { 1, 2, 3, 4, 5 };
    lock_event_window_t w;
    lock_event_t ev;
    char json[320];
    uint64_t id;

    lock_event_window_init(&w);

    id = lock_event_window_record_uid(&w, 1000u, LOCK_EVENT_METHOD_CARD, 42u,
                                      uid4, 4u, LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id == 1u);
    CHECK(lock_event_window_find(&w, 1u, &ev) == 1);
    CHECK(ev.uid_len == 4u && memcmp(ev.uid, uid4, 4u) == 0);
    CHECK(ev.credential_ref == 0x01020304u);
    CHECK(lock_event_window_format_event(&ev, json, sizeof(json)) > 0);
    CHECK(strstr(json, "\"uid\":\"01020304\"") != NULL);
    CHECK(strstr(json, "\"personId\":42") != NULL);

    id = lock_event_window_record_uid(&w, 1001u, LOCK_EVENT_METHOD_CARD, 42u,
                                      uid7, 7u, LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id == 2u);
    CHECK(lock_event_window_find(&w, 2u, &ev) == 1);
    CHECK(ev.uid_len == 7u && memcmp(ev.uid, uid7, 7u) == 0);
    CHECK(ev.credential_ref == 0u);
    CHECK(lock_event_window_format_event(&ev, json, sizeof(json)) > 0);
    CHECK(strstr(json, "\"uid\":\"01020304050607\"") != NULL);
    CHECK(strstr(json, "01020304\"") == NULL);

    id = lock_event_window_record_uid(&w, 1002u, LOCK_EVENT_METHOD_CARD, 43u,
                                      uid10, 10u, LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id == 3u);
    CHECK(lock_event_window_find(&w, 3u, &ev) == 1);
    CHECK(ev.uid_len == 10u && memcmp(ev.uid, uid10, 10u) == 0);
    CHECK(lock_event_window_format_event(&ev, json, sizeof(json)) > 0);
    CHECK(strstr(json, "\"uid\":\"112233445566778899AA\"") != NULL);

    /* 不支持的长度明确拒绝（ERR_UID_LEN），不截断、不入窗、不推进高水位。 */
    CHECK(lock_event_window_add_uid(&w, 4u, 1003u, LOCK_EVENT_METHOD_CARD, 44u,
                                    uid5, 5u, LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_UID_LEN);
    CHECK(lock_event_window_record_uid(&w, 1003u, LOCK_EVENT_METHOD_CARD, 44u,
                                       uid4, 3u, LOCK_EVENT_RESULT_OK, 1u) == 0u);
    CHECK(lock_event_window_record_uid(&w, 1003u, LOCK_EVENT_METHOD_CARD, 44u,
                                       uid4, 11u, LOCK_EVENT_RESULT_OK, 1u) == 0u);
    CHECK(lock_event_window_record_uid(&w, 1003u, LOCK_EVENT_METHOD_CARD, 44u,
                                       uid4, 0u, LOCK_EVENT_RESULT_OK, 1u) == 0u);
    CHECK(lock_event_window_record_uid(&w, 1003u, LOCK_EVENT_METHOD_CARD, 44u,
                                       NULL, 4u, LOCK_EVENT_RESULT_OK, 1u) == 0u);
    CHECK(lock_event_window_add_uid(&w, 4u, 1003u, LOCK_EVENT_METHOD_FP, 44u,
                                    uid7, 7u, LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_ARG);
    CHECK(lock_event_window_count(&w) == 3u);
    CHECK(lock_event_window_find(&w, 4u, NULL) == 0);
    CHECK(lock_event_window_record_uid(&w, 1004u, LOCK_EVENT_METHOD_CARD, 44u,
                                       uid4, 4u, LOCK_EVENT_RESULT_DENY, 1u) == 4u);

    /* 旧 4 字节数值入口按大端保存为 4 字节 UID，不改变语义。 */
    CHECK(lock_event_window_add(&w, 5u, 1005u, LOCK_EVENT_METHOD_CARD, 45u,
                                0x936A6516u, LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_OK);
    CHECK(lock_event_window_find(&w, 5u, &ev) == 1);
    CHECK(ev.uid_len == 4u && ev.credential_ref == 0x936A6516u);
    CHECK(lock_event_window_format_event(&ev, json, sizeof(json)) > 0);
    CHECK(strstr(json, "\"uid\":\"936A6516\"") != NULL);
}

static void test_validation_boundaries(void)
{
    lock_event_window_t w;
    lock_event_t ev;
    char json[320];

    lock_event_window_init(&w);

    /* 指纹页 0 是合法页号，必须显式保留并输出。 */
    CHECK(lock_event_window_record(&w, 1000u, LOCK_EVENT_METHOD_FP, 42u, 0u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 1u);
    CHECK(lock_event_window_find(&w, 1u, &ev) == 1);
    CHECK(ev.method == LOCK_EVENT_METHOD_FP && ev.credential_ref == 0u && ev.uid_len == 0u);
    CHECK(lock_event_window_format_event(&ev, json, sizeof(json)) > 0);
    CHECK(strstr(json, "\"credentialRef\":0") != NULL);

    /* 指纹页越界、非 F 携带凭据：明确拒绝，不推进事件号。 */
    CHECK(lock_event_window_add(&w, 2u, 1001u, LOCK_EVENT_METHOD_FP, 42u, 1000u,
                                LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_CRED);
    CHECK(lock_event_window_record(&w, 1001u, LOCK_EVENT_METHOD_PIN, 42u, 1u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 0u);
    CHECK(lock_event_window_record(&w, 1001u, LOCK_EVENT_METHOD_REMOTE, 42u, 1u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 0u);
    CHECK(lock_event_window_record(&w, 1001u, LOCK_EVENT_METHOD_TEMP, 42u, 1u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 0u);

    /* 非法可信度 / 结果 / 方法 / 时间上限：拒绝，不生成事件。 */
    CHECK(lock_event_window_record(&w, 1001u, LOCK_EVENT_METHOD_PIN, 42u, 0u,
                                   LOCK_EVENT_RESULT_OK, 2u) == 0u);
    CHECK(lock_event_window_record(&w, 1001u, LOCK_EVENT_METHOD_PIN, 42u, 0u,
                                   LOCK_EVENT_RESULT_OK, 9u) == 0u);
    CHECK(lock_event_window_record(&w, 1001u, LOCK_EVENT_METHOD_PIN, 42u, 0u,
                                   2u, 1u) == 0u);
    CHECK(lock_event_window_record(&w, 1001u, 9u, 42u, 0u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 0u);
    CHECK(lock_event_window_record(&w, LOCK_EVENT_TIME_MAX_MS + 1u, LOCK_EVENT_METHOD_PIN,
                                   42u, 0u, LOCK_EVENT_RESULT_OK, 1u) == 0u);
    CHECK(lock_event_window_count(&w) == 1u);

    /* 拒绝结果保留原始发生时间与不可信标记，但 format 仍显式输出 DENY/deny。 */
    CHECK(lock_event_window_add(&w, 2u, 1234u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                LOCK_EVENT_RESULT_DENY, 0u) == LOCK_EVENT_OK);
    CHECK(lock_event_window_find(&w, 2u, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_DENY && ev.time_trusted == 0u);
    CHECK(lock_event_window_format_event(&ev, json, sizeof(json)) > 0);
    CHECK(strstr(json, "\"kind\":\"DENY\"") != NULL);
    CHECK(strstr(json, "\"result\":\"deny\"") != NULL);
    CHECK(strstr(json, "\"timeTrusted\":0") != NULL);
}

static void test_seq_and_sync_next(void)
{
    lock_event_window_t w;
    lock_event_t out;
    lock_event_sync_plan_t plan;
    uint32_t count;
    uint32_t idx;

    lock_event_window_init(&w);
    CHECK(lock_event_window_add(&w, 5u, 10u, LOCK_EVENT_METHOD_CARD, 7u,
                                0x936A6516u, LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_OK);
    /* 同号再入窗拒绝（按设备+事件号去重的最底层保障）。 */
    CHECK(lock_event_window_add(&w, 5u, 11u, LOCK_EVENT_METHOD_CARD, 7u,
                                0x936A6516u, LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_SEQ);
    /* 倒退号拒绝。 */
    CHECK(lock_event_window_add(&w, 4u, 11u, LOCK_EVENT_METHOD_CARD, 7u,
                                0x936A6516u, LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_SEQ);
    /* 允许跳号（预留未用）。 */
    CHECK(lock_event_window_add(&w, 9u, 20u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                LOCK_EVENT_RESULT_DENY, 1u) == LOCK_EVENT_OK);
    CHECK(lock_event_window_record(&w, 30u, LOCK_EVENT_METHOD_TEMP, 8u, 0u,
                                   LOCK_EVENT_RESULT_OK, 0u) == 10u);
    CHECK(lock_event_window_count(&w) == 3u);
    CHECK(lock_event_window_find(&w, 10u, &out) == 1);
    CHECK(out.time_trusted == 0u && out.occurred_ms == 30u);

    CHECK(lock_event_window_add(&w, 11u, 5u, LOCK_EVENT_METHOD_CARD, 0u, 0u,
                                LOCK_EVENT_RESULT_OK, 2u) == LOCK_EVENT_ERR_ARG);
    CHECK(lock_event_window_add(&w, 11u, 5u, 9u, 0u, 0u,
                                LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_ARG);
    CHECK(lock_event_window_add(&w, 0u, 5u, LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_ARG);
    CHECK(lock_event_window_add(&w, 11u, LOCK_EVENT_TIME_MAX_MS + 1u,
                                LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_ERR_ARG);
    CHECK(lock_event_window_count(&w) == 3u);
    CHECK(lock_event_window_find(&w, 11u, NULL) == 0);

    /* 01 约定入口：sync_begin 返回条数；sync_next 按 id 升序取比 after_id 大的条目。 */
    CHECK(lock_event_window_sync_begin(&w, 5u, &count) == LOCK_EVENT_OK);
    CHECK(count == 2u);
    idx = 0u;
    CHECK(lock_event_window_sync_next(&w, 5u, &idx, &out) == 1 && out.id == 9u);
    CHECK(lock_event_window_sync_next(&w, 5u, &idx, &out) == 1 && out.id == 10u);
    CHECK(lock_event_window_sync_next(&w, 5u, &idx, &out) == 0);
    CHECK(lock_event_window_sync_next(&w, 5u, NULL, &out) == -1);
    CHECK(lock_event_window_sync_plan(&w, 5u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.count == 2u && plan.first_pending_id == 9u && plan.last_retained_id == 10u);
    CHECK(lock_event_window_sync_plan(&w, 5u, NULL) == LOCK_EVENT_ERR_ARG);
    CHECK(lock_event_window_sync_begin(&w, LOCK_EVENT_ID_MAX + 1u, &count) == LOCK_EVENT_ERR_ARG);
}

static void test_eviction_conflict_and_repull(void)
{
    lock_event_window_t w;
    lock_event_sync_plan_t plan;
    lock_event_gap_info_t gap;
    lock_event_t ev;
    uint32_t count;
    uint64_t i;

    lock_event_window_init(&w);
    /* 填满 64 条并多写 16 条 -> 保留 17..80，淘汰 1..16。 */
    for (i = 1u; i <= 80u; i++)
    {
        uint64_t id = lock_event_window_record(&w, 1700000000000ULL + i,
                                               (uint8_t)(i % 3u), (uint32_t)(i + 1000u),
                                               (((i % 3u) == 2u) && ((i % 2u) != 0u)) ? 3u : 0u,
                                               (uint8_t)((i % 5u == 0u) ? LOCK_EVENT_RESULT_DENY
                                                                        : LOCK_EVENT_RESULT_OK),
                                               1u);
        CHECK(id == i);
    }
    CHECK(lock_event_window_count(&w) == LOCK_EVENT_WINDOW_CAPACITY);
    lock_event_window_gap_info(&w, &gap);
    CHECK(gap.retained_count == 64u);
    CHECK(gap.evicted_count == 16u);
    CHECK(gap.evicted_through == 16u);
    CHECK(lock_event_window_peek_at(&w, 0u, &ev) == 0 && ev.id == 17u);
    CHECK(lock_event_window_peek_at(&w, 63u, &ev) == 0 && ev.id == 80u);
    CHECK(lock_event_window_find(&w, 16u, NULL) == 0);

    /* D4：游标早于已淘汰事件 -> CONFLICT(10)，缺口明确记录。 */
    CHECK(lock_event_window_sync_plan(&w, 10u, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.conflict == 1u);
    CHECK(plan.count == 0u);
    CHECK(plan.gap_from == 11u);
    CHECK(plan.gap_to == 16u);
    CHECK(lock_event_window_sync_begin(&w, 10u, &count) == LOCK_EVENT_CONFLICT);
    CHECK(count == 0u);
    lock_event_window_gap_info(&w, &gap);
    CHECK(gap.conflict_count == 2u);
    CHECK(gap.last_after_id == 10u);
    CHECK(gap.last_gap_from == 11u);
    CHECK(gap.last_gap_to == 16u);

    /* 边界：游标恰为淘汰水位 16 可续传（17..80 全保留）。 */
    CHECK(lock_event_window_sync_begin(&w, 16u, &count) == LOCK_EVENT_OK);
    CHECK(count == 64u);
    CHECK(lock_event_window_sync_plan(&w, 16u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.conflict == 0u && plan.count == 64u && plan.first_pending_id == 17u);
    /* 游标 79 只剩 80。 */
    CHECK(lock_event_window_sync_begin(&w, 79u, &count) == LOCK_EVENT_OK);
    CHECK(count == 1u);
    CHECK(lock_event_window_sync_plan(&w, 79u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.count == 1u && plan.first_pending_id == 80u);
    /* 游标为最新 -> 0 条。 */
    CHECK(lock_event_window_sync_begin(&w, 80u, &count) == LOCK_EVENT_OK);
    CHECK(count == 0u);
    CHECK(lock_event_window_sync_plan(&w, 80u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.count == 0u && plan.first_pending_id == 0u);

    /* 人工确认后以 afterId=0 重拉：返回仍保留的 64 条窗口（17..80）。 */
    CHECK(lock_event_window_sync_begin(&w, 0u, &count) == LOCK_EVENT_OK);
    CHECK(count == 64u);
    CHECK(lock_event_window_sync_plan(&w, 0u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.conflict == 0u);
    CHECK(plan.count == 64u);
    CHECK(plan.first_pending_id == 17u);
    CHECK(plan.last_retained_id == 80u);
    CHECK(lock_event_window_peek_at(&w, 0u, &ev) == 0 && ev.id == 17u);
    CHECK(lock_event_window_peek_at(&w, 63u, &ev) == 0 && ev.id == 80u);

    /* 游标 0 在无淘汰时同样返回全部保留事件；空窗口返回 0。 */
    {
        lock_event_window_t empty;
        lock_event_window_init(&empty);
        CHECK(lock_event_window_sync_begin(&empty, 0u, &count) == LOCK_EVENT_OK);
        CHECK(count == 0u);
        CHECK(lock_event_window_sync_plan(&empty, 0u, &plan) == LOCK_EVENT_OK);
        CHECK(plan.count == 0u && plan.last_retained_id == 0u);
    }

    /* 再淘汰至 20，游标 16 也变成缺口 17..20。 */
    for (i = 81u; i <= 84u; i++)
    {
        CHECK(lock_event_window_record(&w, 1700000000000ULL + i, LOCK_EVENT_METHOD_PIN,
                                       0u, 0u, LOCK_EVENT_RESULT_OK, 1u) == i);
    }
    CHECK(lock_event_window_sync_plan(&w, 16u, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.gap_from == 17u && plan.gap_to == 20u);
}

static void test_cursor_64bit_and_reboot_restore(void)
{
    lock_event_window_t w;
    lock_event_window_t rebooted;
    lock_event_window_state_t st;
    lock_event_sync_plan_t plan;
    lock_event_t ev;
    uint32_t count;
    uint64_t id;

    lock_event_window_init(&w);
    /* 跨越 32 位边界：0xFFFFFFFE → 0xFFFFFFFF → 0x100000000。 */
    CHECK(lock_event_window_add(&w, 0xFFFFFFFEULL, 10u, LOCK_EVENT_METHOD_PIN, 7u, 0u,
                                LOCK_EVENT_RESULT_OK, 1u) == LOCK_EVENT_OK);
    id = lock_event_window_record(&w, 11u, LOCK_EVENT_METHOD_FP, 7u, 5u,
                                  LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id == 0xFFFFFFFFULL);
    id = lock_event_window_record(&w, 12u, LOCK_EVENT_METHOD_PIN, 7u, 0u,
                                  LOCK_EVENT_RESULT_OK, 1u);
    CHECK(id == 0x100000000ULL);
    CHECK(lock_event_window_sync_begin(&w, 0xFFFFFFFEULL, &count) == LOCK_EVENT_OK);
    CHECK(count == 2u);
    CHECK(lock_event_window_sync_plan(&w, 0xFFFFFFFEULL, &plan) == LOCK_EVENT_OK);
    CHECK(plan.first_pending_id == 0xFFFFFFFFULL);
    CHECK(plan.last_retained_id == 0x100000000ULL);

    /* 正常重启：持久层保存高水位与已淘汰水位，恢复后从高水位 +1 继续。 */
    lock_event_window_export_state(&w, &st);
    CHECK(st.last_id == 0x100000000ULL && st.evicted_through == 0u);
    st.last_id = 0x100000005ULL;          /* 模拟重启前还分配过更大的号 */
    st.evicted_through = 0xFFFFFFFFULL;   /* 且 0xFFFFFFFE 及以前已淘汰 */
    lock_event_window_init(&rebooted);
    CHECK(lock_event_window_restore_state(&rebooted, &st) == LOCK_EVENT_OK);
    CHECK(lock_event_window_count(&rebooted) == 0u);
    CHECK(lock_event_window_record(&rebooted, 20u, LOCK_EVENT_METHOD_PIN, 7u, 0u,
                                   LOCK_EVENT_RESULT_OK, 1u) == 0x100000006ULL);
    CHECK(lock_event_window_find(&rebooted, 0x100000006ULL, &ev) == 1);
    /* P1-3：重启前已分配但正文丢失的 0x100000000..0x100000005 亦须报缺口，不能静默成功。 */
    CHECK(lock_event_window_sync_plan(&rebooted, 0xFFFFFFFEULL - 1u, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.gap_from == 0xFFFFFFFEULL && plan.gap_to == 0x100000005ULL);
    /* 游标 0xFFFFFFFF 之后仍有已分配但正文丢失的事件（0x100000000..5）-> 仍 CONFLICT。 */
    CHECK(lock_event_window_sync_plan(&rebooted, 0xFFFFFFFFULL, &plan) == LOCK_EVENT_CONFLICT);
    CHECK(plan.gap_from == 0x100000000ULL && plan.gap_to == 0x100000005ULL);
    /* 已到最新 0x100000006（本窗口唯一保留事件）：无缺口、无待发。 */
    CHECK(lock_event_window_sync_plan(&rebooted, 0x100000006ULL, &plan) == LOCK_EVENT_OK);
    CHECK(plan.count == 0u);

    /* 非法恢复状态拒绝且不修改窗口。 */
    st.evicted_through = st.last_id + 1u;
    CHECK(lock_event_window_restore_state(&rebooted, &st) == LOCK_EVENT_ERR_ARG);
    CHECK(lock_event_window_count(&rebooted) == 1u);
    st.last_id = LOCK_EVENT_ID_MAX + 1u;
    st.evicted_through = 0u;
    CHECK(lock_event_window_restore_state(&rebooted, &st) == LOCK_EVENT_ERR_ARG);

    /* 事件号上限：到 2^53-1 后不再分配、不回绕、不复用。 */
    lock_event_window_init(&w);
    st.last_id = LOCK_EVENT_ID_MAX;
    st.evicted_through = 0u;
    CHECK(lock_event_window_restore_state(&w, &st) == LOCK_EVENT_OK);
    CHECK(lock_event_window_record(&w, 30u, LOCK_EVENT_METHOD_PIN, 1u, 0u,
                                   LOCK_EVENT_RESULT_DENY, 1u) == 0u);
    CHECK(lock_event_window_count(&w) == 0u);
    st.last_id = LOCK_EVENT_ID_MAX - 1u;
    CHECK(lock_event_window_restore_state(&w, &st) == LOCK_EVENT_OK);
    CHECK(lock_event_window_record(&w, 30u, LOCK_EVENT_METHOD_PIN, 1u, 0u,
                                   LOCK_EVENT_RESULT_DENY, 1u) == LOCK_EVENT_ID_MAX);
    CHECK(lock_event_window_record(&w, 31u, LOCK_EVENT_METHOD_PIN, 1u, 0u,
                                   LOCK_EVENT_RESULT_DENY, 1u) == 0u);
    CHECK(lock_event_window_count(&w) == 1u);
}

int main(void)
{
    test_ram_accounting();
    test_basic_and_transport_json();
    test_uid_lengths_and_reject_truncation();
    test_validation_boundaries();
    test_seq_and_sync_next();
    test_eviction_conflict_and_repull();
    test_cursor_64bit_and_reboot_restore();

    printf("test_lock_event_window: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
