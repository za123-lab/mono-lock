/*
 * test_lock_integ_temp_admin.c —— C 板端管理 TEMPPW / MODE（op8..14）真实 lock_integ 端到端测试。
 *
 * 定位：以只读方式 #include 真实 firmware/src/app/lock_integ.c，复用 SIM 内存存储与外设替身
 * （sim_core），验证新增管理入口的行为（docs/43 §3）：
 *   1) 未绑定管理守卫 → 所有 op 返回 LOCK_ACCESS_ERR_AUTH(-8)，不执行；
 *   2) 绑定含 op8..14 的会话后：MODE PEEK 查询/设置落盘一致（默认关闭）；
 *   3) TEMPPW ADD/LIST/GET/DEL/CLR 全链路，ref/expireSec/maxUses/left 正确、越界返回 -3；
 *   4) 无可信时间拒绝签发（LOCK_PIN_TEMP_ERR_TIME）；错误会话 id 拒绝（-8）；
 *   5) 存储写失败：MODE 设置保持旧值（回滚）、TEMP ADD 不报成功（负值）。
 *
 * 仅验证新增及受影响路径；不替代实板 TP（H1-03/H1-04 仍待实板验证）。
 */
#include <stdio.h>
#include <string.h>
#include "sim_core.h"

#include "../../src/app/lock_integ.c"

static uint32_t g_rand_state = 0x12345678u;

static int test_rand_fill(void *ctx, uint8_t *out, uint32_t len)
{
    uint32_t *s = (uint32_t *)ctx;
    uint32_t i;

    for (i = 0u; i < len; i++)
    {
        *s = (*s * 1103515245u) + 12345u;
        out[i] = (uint8_t)((*s >> 16) & 0xFFu);
    }
    return 1;
}

static const lock_pin_random_if_t g_rand = { &g_rand_state, test_rand_fill };

static int g_checks;
static int g_fails;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

int main(void)
{
    uint16_t cnt = 0u;
    int en = -1;
    char ref[24];
    lock_pin_temp_view_t v;
    int rc;

    sim_reset(); /* 真实 lock_integ 初始化 + SIM 内存 store 默认启用 */
    lock_integ_bind_random(&g_rand);
    lock_integ_set_clock(1800000000u, 1u);

    /* 1) 未绑定管理守卫：所有管理 op 拒绝 -8，不执行。 */
    CHECK(lock_integ_admin_temp_list(0x7001u, &cnt) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_mode_peek_get(0x7001u, &en) == LOCK_ACCESS_ERR_AUTH);

    /* 绑定含 op8..14 的完整会话（0x7FFE）。 */
    sim_admin_bind_stub_mask(0x7001u, 0x7FFEu);

    /* 录入引导经真实反馈仲裁送到模拟串口；取消、超时不能报成功。 */
    {
        sim_snapshot_t snap;
        CHECK(lock_integ_admin_card_enroll_begin(0x7001u, 0u, 0u) == 0);
        sim_advance_ms(50u);
        sim_snapshot(&snap);
        CHECK(snap.last_voice == TTS_ID_CARD_WAIT);
        lock_integ_admin_cancel();
        sim_advance_ms(50u);
        sim_snapshot(&snap);
        CHECK(snap.last_voice == TTS_ID_CANCEL);
        CHECK(lock_integ_admin_card_enroll_begin(0x7001u, 0u, 100u) == 0);
        sim_advance_ms(150u);
        sim_snapshot(&snap);
        CHECK(snap.last_voice == TTS_ID_TIMEOUT);
    }

    /* 2) MODE PEEK：默认关闭 → 开 → 关，读写一致。 */
    CHECK(lock_integ_admin_mode_peek_get(0x7001u, &en) == 0 && en == 0);
    CHECK(lock_integ_admin_mode_peek_set(0x7001u, 1) == 0);
    CHECK(lock_integ_admin_mode_peek_get(0x7001u, &en) == 0 && en == 1);
    CHECK(lock_integ_admin_mode_peek_set(0x7001u, 0) == 0);
    CHECK(lock_integ_admin_mode_peek_get(0x7001u, &en) == 0 && en == 0);

    /* 3) TEMPPW ADD：避开演示普通码 123456。 */
    memset(ref, 0, sizeof(ref));
    rc = lock_integ_admin_temp_add(0x7001u, "905317", 1800003600u, 2u, ref, sizeof(ref));
    CHECK(rc == 0);
    CHECK(ref[0] == 't' && strlen(ref) == 17u);

    /* 4) LIST / GET：详情字段正确；索引越界返回 -3。 */
    CHECK(lock_integ_admin_temp_list(0x7001u, &cnt) == 0 && cnt == 1u);
    memset(&v, 0, sizeof(v));
    CHECK(lock_integ_admin_temp_get(0x7001u, 0u, &v) == 0);
    CHECK(strcmp(v.ref, ref) == 0);
    CHECK(v.expire_sec == 1800003600u && v.max_uses == 2u && v.left == 2u);
    CHECK(lock_integ_admin_temp_get(0x7001u, 1u, &v) == LOCK_ACCESS_ERR_NOTFOUND);

    sim_reboot();
    sim_admin_bind_stub_mask(0x7001u, 0x7FFEu);
    lock_integ_bind_random(&g_rand);
    lock_integ_set_clock(1800000000u, 1u);
    CHECK(lock_integ_admin_temp_get(0x7001u, 0u, &v) == 0);
    CHECK(strcmp(v.ref, ref) == 0 && v.left == 2u);
    {
        lock_credential_page_t rows;
        int j;
        CHECK(lock_integ_net_list(0, 255, &rows) == 0 && rows.count == 0u);
        CHECK(lock_integ_net_list(0, -1, &rows) == 0 && rows.count == s_access.card_count);
        CHECK(rows.count > 0u && !memcmp(rows.items[0].uid, s_access.cards[0].uid, 4u));
        for (j = 24; j >= 0; j--) { s_access.fps[j].page = (uint16_t)(24 - j); }
        s_access.fp_count = 25u;
        CHECK(lock_integ_net_list(1, -1, &rows) == 0 && rows.count == 20u);
        for (j = 0; j < 20; j++) { CHECK(rows.items[j].page == j); }
        CHECK(lock_integ_net_list(1, 19, &rows) == 0 && rows.count == 5u && rows.items[4].page == 24u);
        CHECK(lock_integ_net_list(1, 999, &rows) == 0 && rows.count == 0u);
        sim_reboot();
        sim_admin_bind_stub_mask(0x7001u, 0x7FFEu);
        lock_integ_bind_random(&g_rand);
        lock_integ_set_clock(1800000000u, 1u);
    }

    /* 5) DEL：删除后计数归零。 */
    CHECK(lock_integ_admin_temp_del(0x7001u, ref) == 0);
    CHECK(lock_integ_admin_temp_list(0x7001u, &cnt) == 0 && cnt == 0u);

    /* 6) 再加两条（一条不限次 max=0）；不限次 left 视图为 0；CLR 清空。 */
    CHECK(lock_integ_admin_temp_add(0x7001u, "111000", 1800003600u, 0u, ref, sizeof(ref)) == 0);
    CHECK(lock_integ_admin_temp_add(0x7001u, "222000", 1800003600u, 1u, ref, sizeof(ref)) == 0);
    CHECK(lock_integ_admin_temp_list(0x7001u, &cnt) == 0 && cnt == 2u);
    memset(&v, 0, sizeof(v));
    CHECK(lock_integ_admin_temp_get(0x7001u, 0u, &v) == 0 && v.max_uses == 0u && v.left == 0u);
    CHECK(lock_integ_admin_temp_clear(0x7001u) == 0);
    CHECK(lock_integ_admin_temp_list(0x7001u, &cnt) == 0 && cnt == 0u);

    /* 7) 无可信时间：拒绝签发（业务状态 TEMP_ERR_TIME=2，docs/04 §6）。 */
    lock_integ_set_clock(0u, 0u);
    rc = lock_integ_admin_temp_add(0x7001u, "333000", 1800003600u, 1u, ref, sizeof(ref));
    CHECK(rc == (int)LOCK_PIN_TEMP_ERR_TIME);
    lock_integ_set_clock(1800000000u, 1u);

    /* 8) 错误会话 id：拒绝 -8，不执行。 */
    CHECK(lock_integ_admin_temp_list(0x9999u, &cnt) == LOCK_ACCESS_ERR_AUTH);

    /* 9) 存储写失败：MODE 设置回滚保持旧值；TEMP ADD 不报成功（负值）。 */
    CHECK(lock_integ_admin_mode_peek_get(0x7001u, &en) == 0);
    {
        int before = en;

        sim_store_fail_writes(1);
        rc = lock_integ_admin_mode_peek_set(0x7001u, !before);
        CHECK(rc < 0); /* 落盘失败 → 负值，不报成功 */
        CHECK(lock_integ_admin_mode_peek_get(0x7001u, &en) == 0 && en == before); /* 旧值保持 */
        memset(ref, 0, sizeof(ref));
        rc = lock_integ_admin_temp_add(0x7001u, "444000", 1800003600u, 1u, ref, sizeof(ref));
        CHECK(rc < 0); /* 存储失败不报成功 */
        sim_store_fail_writes(0);
    }

    /* Cold boot after the gateway has already persisted event 6. */
    {
        lock_event_sync_plan_t plan;
        lock_event_t ev;
        uint32_t j;
        CHECK(lock_integ_event_sync_base(6u) != 0); /* persistent history cannot be advanced */
        sim_store_set_enabled(0);
        sim_reset();
        CHECK(lock_integ_store_ready() == 0);
        CHECK(lock_integ_event_sync_base(6u) == 0);
        sim_admin_bind_stub_mask(0x7001u, 0x7FFEu);
        CHECK(lock_integ_admin_card_enroll_begin(0x7001u, 0u, 0u) == LOCK_ACCESS_ERR_STORE);
        CHECK(lock_integ_admin_fp_enroll_begin(0x7001u, 0u, 0u) == LOCK_ACCESS_ERR_STORE);
        CHECK(lock_integ_admin_mode_peek_set(0x7001u, 1) == LOCK_ACCESS_ERR_STORE);
        CHECK(lock_integ_admin_temp_add(0x7001u, "444000", 1800003600u, 1u, ref, sizeof(ref)) == LOCK_ACCESS_ERR_STORE);
        CHECK(s_evwin.count == 0u && s_mgmt_active == 0u);
        CHECK(lock_event_window_record(&s_evwin, 100u, LOCK_EVENT_METHOD_REMOTE, 0u, 0u, LOCK_EVENT_RESULT_OK, 0u) == 7u);
        CHECK(lock_integ_event_sync_base(6u) == 0 && s_evwin.last_id == 7u);
        CHECK(lock_integ_event_sync_base(8u) != 0 && s_evwin.last_id == 7u);
        sim_reboot();
        CHECK(lock_event_window_record(&s_evwin, 123u, LOCK_EVENT_METHOD_PIN, 0u, 0u, LOCK_EVENT_RESULT_DENY, 0u) == 1u);
        CHECK(lock_integ_event_sync_base(LOCK_EVENT_ID_MAX - 1u) != 0);
        CHECK(lock_integ_event_sync_base(6u) == 0);
        CHECK(lock_event_window_sync_plan(&s_evwin, 6u, &plan) == 0 && plan.count == 1u);
        CHECK(lock_event_window_peek_at(&s_evwin, 0u, &ev) == 0 && ev.id == 7u && ev.occurred_ms == 123u);
        sim_reboot();
        for (j = 0u; j < 65u; j++)
        {
            (void)lock_event_window_record(&s_evwin, j, LOCK_EVENT_METHOD_PIN, 0u, 0u, LOCK_EVENT_RESULT_DENY, 0u);
        }
        CHECK(lock_integ_event_sync_base(6u) == 0 && s_evwin.last_id == 71u);
        CHECK(lock_event_window_sync_plan(&s_evwin, 6u, &plan) == LOCK_EVENT_CONFLICT);
        CHECK(lock_integ_event_sync_base(0u) == 0 && s_evwin.last_id == 71u);
    }

    printf("test_lock_integ_temp_admin: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_fails, g_fails);
    return (g_fails == 0) ? 0 : 1;
}