/*
 * test_lock_joint.c — 四模块「真实实现」联合编译/冒烟测试（非内存替身）。
 *
 * 链接真实源：02 lock_access.c、03 lock_pin_policy.c、04 lock_alert.c、05 lock_event_window.c
 * （+ 依赖 lock_deadline.c），头均取当前仓库 firmware/include（不依赖相邻工作树）。
 * 验证 lock_iface.h 聚合后四组真实实现可一起编译、链接、运行，并做基本数据交接与适配函数检查。
 * 见 tools/run-lock-joint.sh。
 *
 * 说明：四组仍在整改，本冒烟不覆盖完整业务闭环（临时码整份快照跨 02/03 落盘、05 跨语言回放等），
 * 那属整改完成后的最终联合验收（docs/27 §8）。
 */
#include <stdio.h>
#include <string.h>
#include "lock_iface.h"

/* 03 注入桩：校验器复用 02 的 PIN 加盐摘要（统一普通密码校验值）；随机源确定性递增保证 ref 唯一。 */
static int vgen(void *ctx, const uint8_t *d, uint8_t len, lock_pin_verifier_t *out)
{
    const uint8_t salt[LOCK_ACCESS_PIN_SALT_LEN] = { 1u, 2u, 3u, 4u };
    (void)ctx;
    memset(out, 0, sizeof(*out));
    memcpy(out->bytes, salt, sizeof(salt));
    lock_access_pin_digest(salt, d, len, &out->bytes[LOCK_ACCESS_PIN_SALT_LEN]);
    return 1;
}
static int vver(void *ctx, const lock_pin_verifier_t *v, const uint8_t *d, uint8_t len)
{
    lock_pin_verifier_t t;
    if (vgen(ctx, d, len, &t) == 0) { return 0; }
    return (memcmp(v->bytes, t.bytes, sizeof(t.bytes)) == 0) ? 1 : 0;
}
static uint32_t g_rs = 1u;
static int rfill(void *ctx, uint8_t *out, uint32_t n)
{
    uint32_t i;
    (void)ctx;
    for (i = 0u; i < n; i++) { out[i] = (uint8_t)(g_rs + i); }
    g_rs++;
    return 1;
}

int main(void)
{
    int chk = 0, fail = 0;
#define CK(c) do { chk++; if (!(c)) { fail++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

    /* 适配函数：错误归一 + 字符方法码→05 数值枚举 */
    CK(lock_iface_status_norm((int)LOCK_ACCESS_ERR_STORE) == LOCK_IFACE_ERR_IO);
    CK(lock_iface_event_method_from_char('F') == LOCK_EVENT_METHOD_FP);
    CK(lock_iface_event_method_from_char('R') == LOCK_EVENT_METHOD_CARD);
    CK(lock_iface_event_method_from_char('?') == 0xFFu);

    /* 02 lock_access：纯内存（store=NULL），建人员、绑卡/指纹页、按页号反查归属 */
    {
        lock_access_t acc;
        uint32_t who = 0u;
        const uint8_t card_x[4] = { 0x11u, 0x22u, 0x33u, 0x44u }; /* 不在演示卡表，避免重复 */
        CK(lock_access_init(&acc, NULL) == LOCK_ACCESS_OK);
        lock_access_admin_set_online(&acc, 1);
        CK(lock_access_user_add_with_id(&acc, 101u, "林同学") == LOCK_ACCESS_OK);
        CK(lock_access_card_add(&acc, card_x, 4u, 101u) == LOCK_ACCESS_OK);
        CK(lock_access_fp_add(&acc, 3u, 101u) == LOCK_ACCESS_OK);
        CK(lock_access_fp_lookup(&acc, 3u, &who) == 1 && who == 101u); /* 指纹页号→人员 */
        CK(lock_access_card_lookup(&acc, card_x, 4u, &who) == 1 && who == 101u);
    }

    /* 03 lock_pin_policy：注入 verifier(=02 digest)/random，创建一次临时码 */
    {
        lock_pin_policy_t pol;
        lock_pin_verifier_if_t vif;
        lock_pin_random_if_t rif;
        lock_pin_verifier_t nv;
        lock_pin_clock_t clk;
        lock_pin_temp_view_t created;
        const uint8_t plain[6] = { 1u, 2u, 3u, 4u, 5u, 6u };
        const uint8_t one[6] = { 1u, 2u, 3u, 4u, 5u, 7u };
        vif.ctx = NULL; vif.generate = vgen; vif.verify = vver;
        rif.ctx = NULL; rif.fill = rfill;
        lock_pin_policy_init(&pol, 0);
        lock_pin_policy_bind_ifaces(&pol, &vif, &rif);
        (void)vgen(NULL, plain, 6u, &nv); /* 普通码校验值（与 02 同摘要算法） */
        clk.unix_sec = 1000u; clk.trusted = 1u;
        CK(lock_pin_policy_temp_add(&pol, one, 6u, 2000u, 1u, &clk, &nv, 6u, &created) == LOCK_PIN_TEMP_OK);
        CK(lock_pin_policy_count(&pol) >= 1u);
    }

    /* 04 lock_alert：每拍传完整 lock_auth 状态，门久开 30 s 触发提醒 */
    {
        lock_alert_t al;
        lock_alert_in_t in;
        lock_alert_out_t out;
        lock_alert_init(&al, 0u);
        memset(&in, 0, sizeof(in));
        in.door_known = 1u; in.door_open = 1u; in.auth_state = LOCK_AUTH_STATE_IDLE;
        in.time_known = 1u; in.hour = 12u;
        in.now_ms = 0u;     lock_alert_tick(&al, &in, &out);
        in.now_ms = 29999u; lock_alert_tick(&al, &in, &out);
        CK((out.events & LOCK_ALERT_EV_LOCKOUT_ALARM) == 0u);
        in.now_ms = 30000u; lock_alert_tick(&al, &in, &out);
        CK(((out.events & LOCK_ALERT_EV_DOOR_LONG_RECORD) != 0u) || (out.door_long_active != 0u));
    }

    /* 05 lock_event_window：uint64 事件号、数值 method、脱敏人员编号 */
    {
        lock_event_window_t w;
        lock_event_t ev;
        uint64_t id1;
        uint32_t cnt = 0u;
        lock_event_window_init(&w);
        id1 = lock_event_window_record(&w, 1000u, (uint8_t)LOCK_EVENT_METHOD_CARD, 101u, 0u,
                                       (uint8_t)LOCK_EVENT_RESULT_OK, 1u);
        CK(id1 != 0u);
        CK(lock_event_window_sync_begin(&w, 0u, &cnt) == LOCK_EVENT_OK);
        CK(cnt == 1u);
        CK(lock_event_window_peek_at(&w, 0u, &ev) == 0 && ev.id == id1 &&
           ev.person_id == 101u && ev.method == (uint8_t)LOCK_EVENT_METHOD_CARD);
    }

    printf("test_lock_joint: %d checks, %d passed, %d failed\n", chk, chk - fail, fail);
    return (fail == 0) ? 0 : 1;
}
