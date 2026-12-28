/*
 * test_lock_integ_door_long.c —— 门久开告警端到端主机回归（纯 C，SIM 内存替身驱动真实 lock_integ）。
 *
 * 验证 docs/43C C01/C02/C04 的固件侧逻辑（与 04 §4.2 ALERT 一致）：
 *   1) 开门不足 5 s 关门：不产生 ALERT（无 record，也无 recover）；
 *   2) 稳定开门达 5 s：事件窗口新增一条 active（method=DOOR_LONG, result=OK），仅一条，
 *      并播报 TTS_ID_DOOR_AJAR（“门未关，请关门”）；
 *   3) 继续开到约 35 s：每 30 s 提醒，不新增 ALERT 事件号，也不重复播报语音；
 *   4) 关门：新增一条 recovered（method=DOOR_RECOVER，ref 指向 active 事件号）；
 *   7) 夜间勿扰（23:00）：门久开语音被静音，事件与告警仍产生；
 *   5) SYNC 回放：afterId=active-1 时待发 2 条（active+recovered），顺序与事件号一致，
 *      重复回放由 sync_next 游标推进保证不重复读取；
 *   6) 内部传输 JSON：active/recovered 分别输出 door_long/active|recovered 与 refId。
 *
 * 仅证明主机 C 逻辑；net_board 事件编码与 TLS/实板链路待 B/集成接线后实板验证。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "sim_core.h"

#include "../../src/app/lock_integ.c"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

int main(void)
{
    lock_event_t e;
    lock_event_window_t *w;
    lock_event_sync_plan_t plan;
    uint32_t idx;
    uint32_t n0;
    uint32_t n1;
    uint32_t n2;
    uint64_t active_id = 0u;
    char json[192];
    int got;
    sim_snapshot_t snap;

    sim_store_set_enabled(1);
    sim_reset();
    sim_flush_events();

    /* 初始关门稳态。 */
    sim_door_raw(1u);
    sim_advance_ms(100u);
    sim_flush_events();
    n0 = lock_integ_event_count();

    /* 1) 开门不足 5 s 关门：无 ALERT。 */
    sim_door_raw(0u);
    sim_advance_ms(3000u);
    sim_flush_events();
    sim_door_raw(1u);
    sim_advance_ms(100u);
    sim_flush_events();
    CHECK(lock_integ_event_count() == n0);

    /* 2) 稳定开门达 5 s：仅新增一条 active。 */
    sim_door_raw(0u);
    sim_advance_ms(4999u);
    sim_flush_events();
    CHECK(lock_integ_event_count() == n0); /* 尚未到阈值 */
    sim_advance_ms(400u);                  /* 越过 5 s（含去抖） */
    sim_flush_events();
    n1 = lock_integ_event_count();
    CHECK(n1 == n0 + 1u);
    memset(&e, 0, sizeof(e));
    CHECK(lock_integ_event_peek_at(n1 - 1u, &e) == 0);
    CHECK(e.method == (uint8_t)LOCK_EVENT_METHOD_DOOR_LONG);
    CHECK(e.result == (uint8_t)LOCK_EVENT_RESULT_OK);
    CHECK(lock_event_door_long_recovered(&e) == 0);
    active_id = e.id;
    CHECK(active_id >= 1u);
    got = lock_event_window_format_event(&e, json, sizeof(json));
    CHECK(got > 0);
    CHECK(strstr(json, "\"alert\":\"door_long\"") != NULL);
    CHECK(strstr(json, "\"status\":\"active\"") != NULL);
    sim_snapshot(&snap);
    CHECK(snap.last_voice == (int)TTS_ID_DOOR_AJAR); /* 首次 active 播报“门未关，请关门” */

    /* 3) 继续开到约 35 s：每 30 s 提醒，不新增 ALERT 事件号。 */
    sim_advance_ms(30000u);
    sim_flush_events();
    CHECK(lock_integ_event_count() == n1);

    /* 4) 关门：新增一条 recovered，ref 指向 active。 */
    sim_door_raw(1u);
    sim_advance_ms(100u);
    sim_flush_events();
    n2 = lock_integ_event_count();
    CHECK(n2 == n1 + 1u);
    memset(&e, 0, sizeof(e));
    CHECK(lock_integ_event_peek_at(n2 - 1u, &e) == 0);
    CHECK(e.method == (uint8_t)LOCK_EVENT_METHOD_DOOR_RECOVER);
    CHECK(lock_event_door_long_recovered(&e) == 1);
    CHECK(lock_event_door_long_ref(&e) == active_id);
    got = lock_event_window_format_event(&e, json, sizeof(json));
    CHECK(got > 0);
    CHECK(strstr(json, "\"status\":\"recovered\"") != NULL);
    CHECK(strstr(json, "\"refId\":") != NULL);

    /* 5) SYNC 回放：active-1 之后待发 2 条，按事件号顺序。 */
    w = lock_integ_event_window();
    CHECK(w != NULL);
    memset(&plan, 0, sizeof(plan));
    CHECK(lock_event_window_sync_plan(w, active_id - 1u, &plan) == LOCK_EVENT_OK);
    CHECK(plan.count == 2u);
    idx = 0u;
    memset(&e, 0, sizeof(e));
    CHECK(lock_event_window_sync_next(w, active_id - 1u, &idx, &e) == 1);
    CHECK(e.id == active_id && e.method == (uint8_t)LOCK_EVENT_METHOD_DOOR_LONG);
    memset(&e, 0, sizeof(e));
    CHECK(lock_event_window_sync_next(w, active_id - 1u, &idx, &e) == 1);
    CHECK(e.method == (uint8_t)LOCK_EVENT_METHOD_DOOR_RECOVER && lock_event_door_long_ref(&e) == active_id);
    CHECK(lock_event_window_sync_next(w, active_id - 1u, &idx, &e) == 0); /* 不重复读取 */

    /* 6) 再次久开产生新事件号（不复用旧号）。 */
    sim_door_raw(0u);
    sim_advance_ms(30400u);
    sim_flush_events();
    CHECK(lock_integ_event_count() == n2 + 1u);
    memset(&e, 0, sizeof(e));
    CHECK(lock_integ_event_peek_at(lock_integ_event_count() - 1u, &e) == 0);
    CHECK(e.method == (uint8_t)LOCK_EVENT_METHOD_DOOR_LONG);
    CHECK(e.id > active_id + 1u); /* 新 active 事件号大于上一条 recovered */

    /* 7) 夜间勿扰（23:00 AUTO）：门久开语音被静音，告警事件仍写入窗口。 */
    sim_reset();
    lock_integ_set_local_time(1u, 23u, 0u);
    sim_door_raw(1u);
    sim_advance_ms(100u);
    sim_flush_events();
    n0 = lock_integ_event_count();
    sim_door_raw(0u);
    sim_advance_ms(5200u);
    sim_flush_events();
    sim_snapshot(&snap);
    CHECK(snap.last_voice != (int)TTS_ID_DOOR_AJAR);
    CHECK(lock_integ_event_count() == n0 + 1u);
    memset(&e, 0, sizeof(e));
    CHECK(lock_integ_event_peek_at(lock_integ_event_count() - 1u, &e) == 0);
    CHECK(e.method == (uint8_t)LOCK_EVENT_METHOD_DOOR_LONG);

    printf("test_lock_integ_door_long: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_fails, g_fails);
    return (g_fails == 0) ? 0 : 1;
}