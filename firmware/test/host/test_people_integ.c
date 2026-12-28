/*
 * test_people_integ.c — v0.6.0 人员管理真实 lock_integ 宿主端到端（SIM 内存 store 替身）。
 *
 * 只读 #include 真实 lock_integ.c，验证：
 *   1) op16..25 管理入口：守卫鉴权、USER ADD/LIST/{id}/NEXT/RENAME/SET_ENABLED/DEL、
 *      CARDBIND/FPBIND/PINBIND（含显式解绑与错误码）；
 *   2) 本地认证真实检查人员状态：停用人员的卡/指纹/普通 PIN 全部拒绝且无开锁通知，
 *      DENY 事件携带正确人员编号；其它人员/未绑定凭据不受影响；
 *   3) 停用保护：DEL、显式 null 解绑、改绑、绑定停用人员、同码重设 PIN 均被拒绝（10）；
 *      更换有效新码允许；重新启用后原绑定恢复、改名/启用状态落盘；
 *   4) 重启恢复（sim_reboot 保留 store）：停用/改名/绑定持久化生效；
 *   5) 存储写失败：返回 -5 并回滚到旧快照，不报成功、不丢旧数据。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "sim_core.h"

#include "../../src/app/lock_integ.c"

static uint32_t g_rand_state = 0x13579BDFu;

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

static int g_checks = 0;
static int g_fails = 0;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define SID 0x7001u
#define MASK 0x03FFFFFEu

static const uint8_t C1[4] = { 0xA1u, 0xA2u, 0xA3u, 0xA4u };
static const uint8_t C2[4] = { 0xB1u, 0xB2u, 0xB3u, 0xB4u };
static const uint8_t C3[4] = { 0xC1u, 0xC2u, 0xC3u, 0xC4u };
static const uint8_t C4[4] = { 0xD1u, 0xD2u, 0xD3u, 0xD4u };
static const uint8_t C5[4] = { 0xE1u, 0xE2u, 0xE3u, 0xE4u };

static void boot_fresh(void)
{
    sim_store_set_enabled(1);
    sim_reset();
    sim_admin_bind_stub_mask(SID, MASK);
    lock_integ_bind_random(&g_rand);
    lock_integ_set_clock(1800000000u, 1u);
    sim_door_raw(1u);
    sim_advance_ms(100u);
    sim_flush_events();
}

static void reboot_keep_store(void)
{
    sim_reboot();
    sim_admin_bind_stub_mask(SID, MASK);
    lock_integ_bind_random(&g_rand);
    lock_integ_set_clock(1800000000u, 1u);
    sim_door_raw(1u);
    sim_advance_ms(100u);
    sim_flush_events();
}

/* 成功开锁后等待回到 IDLE（门保持关闭，不触发门久开）。 */
static void wait_idle(void)
{
    sim_advance_ms(5300u);
    sim_flush_events();
}

static int seed_card(const uint8_t *uid, uint32_t user)
{
    int rc;
    lock_access_admin_set_online(&s_access, 1);
    rc = (int)lock_access_card_add(&s_access, uid, 4u, user);
    if (rc == 0) { rc = (int)lock_access_flush(&s_access); }
    lock_access_admin_set_online(&s_access, 0);
    return rc;
}

static int seed_fp(uint16_t page, uint32_t user)
{
    int rc;
    lock_access_admin_set_online(&s_access, 1);
    rc = (int)lock_access_fp_add(&s_access, page, user);
    if (rc == 0) { rc = (int)lock_access_flush(&s_access); }
    lock_access_admin_set_online(&s_access, 0);
    return rc;
}

static int last_event(lock_event_t *e)
{
    uint32_t n = lock_integ_event_count();
    memset(e, 0, sizeof(*e));
    if (n == 0u) { return 0; }
    return (lock_integ_event_peek_at(n - 1u, e) == 0) ? 1 : 0;
}

static int swipe_card(const uint8_t *uid, lock_event_t *out_ev)
{
    uint32_t before = sim_unlock_notify_count();
    sim_card_present(uid, 4u);
    sim_advance_ms(120u);
    sim_card_remove();
    sim_advance_ms(400u);
    sim_flush_events();
    if (out_ev != NULL) { CHECK(last_event(out_ev) == 1); }
    return (int)(sim_unlock_notify_count() - before);
}

static int use_fp(uint16_t page, lock_event_t *out_ev)
{
    uint32_t before = sim_unlock_notify_count();
    sim_finger_page((int)FP_AUTH_OK, page);
    sim_advance_ms(400u);
    sim_flush_events();
    if (out_ev != NULL) { CHECK(last_event(out_ev) == 1); }
    return (int)(sim_unlock_notify_count() - before);
}

static int use_pin(const char *digits, lock_event_t *out_ev)
{
    uint32_t before = sim_unlock_notify_count();
    sim_type_digits(digits);
    sim_press_hash();
    sim_advance_ms(150u);
    sim_flush_events();
    if (out_ev != NULL) { CHECK(last_event(out_ev) == 1); }
    return (int)(sim_unlock_notify_count() - before);
}

int main(void)
{
    char h24[73];
    char name[LOCK_INTEG_ADMIN_NAME_CAP];
    uint16_t cnt = 0u;
    uint32_t uid_out = 0u;
    int en = -1;
    int rc;
    lock_event_t ev;
    int i;

    for (i = 0; i < 24; i++)
    {
        h24[i * 3 + 0] = (char)0xE5;
        h24[i * 3 + 1] = (char)0xBC;
        h24[i * 3 + 2] = (char)0xA0;
    }
    h24[72] = '\0';

    boot_fresh();

    /* ---- 1) 未绑定守卫 / 错误会话：全部拒绝 -8，不执行 ---- */
    sim_admin_unbind();
    CHECK(lock_integ_admin_user_add(SID, 100u, "甲") == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_user_count(SID, &cnt) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_user_get(SID, 100u, name, sizeof(name)) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_user_next(SID, 0u, &uid_out, name, sizeof(name), &en) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_user_rename(SID, 100u, "乙") == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_user_set_enabled(SID, 100u, 0) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_user_delete(SID, 100u) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_card_bind(SID, C1, 4u, 100u) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_fp_bind(SID, 3u, 100u) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_integ_admin_pin_bind(SID, 100u) == LOCK_ACCESS_ERR_AUTH);
    sim_admin_bind_stub_mask(SID, MASK);
    CHECK(lock_integ_admin_user_count(SID, &cnt) == 0 && cnt == 0u);
    CHECK(lock_integ_admin_user_add(0x9999u, 100u, "甲") == LOCK_ACCESS_ERR_AUTH);

    /* ---- 2) USER 新增/查询/列表/改名/启用停用 ---- */
    CHECK(lock_integ_admin_user_add(SID, 100u, "甲") == 0);
    CHECK(lock_integ_admin_user_add(SID, 101u, "乙") == 0);
    CHECK(lock_integ_admin_user_add(SID, 102u, h24) == 0);
    CHECK(lock_integ_admin_user_add(SID, 100u, "重号") == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_user_add(SID, 103u, " 丙") == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_integ_admin_user_add(SID, 0u, "丁") == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_integ_admin_user_count(SID, &cnt) == 0 && cnt == 3u);

    memset(name, 0, sizeof(name));
    CHECK(lock_integ_admin_user_get(SID, 102u, name, sizeof(name)) == 0);
    CHECK(strcmp(name, h24) == 0);
    CHECK(lock_integ_admin_user_get(SID, 999u, name, sizeof(name)) == LOCK_ACCESS_ERR_NOTFOUND);
    CHECK(lock_integ_admin_user_get(SID, 100u, name, sizeof(name)) == 0 && strcmp(name, "甲") == 0);

    /* NEXT 按编号数值找最小后继，不依赖槽位顺序（100 → 101 → 102 → 末尾） */
    CHECK(lock_integ_admin_user_next(SID, 0u, &uid_out, name, sizeof(name), &en) == 0);
    CHECK(uid_out == 100u && en == 1 && strcmp(name, "甲") == 0);
    CHECK(lock_integ_admin_user_next(SID, 100u, &uid_out, name, sizeof(name), &en) == 0);
    CHECK(uid_out == 101u && en == 1 && strcmp(name, "乙") == 0);
    CHECK(lock_integ_admin_user_next(SID, 101u, &uid_out, name, sizeof(name), &en) == 0);
    CHECK(uid_out == 102u && en == 1 && strcmp(name, h24) == 0);
    name[0] = 'x';
    CHECK(lock_integ_admin_user_next(SID, 102u, &uid_out, name, sizeof(name), &en) == 0);
    CHECK(uid_out == 0u && name[0] == '\0');

    CHECK(lock_integ_admin_user_rename(SID, 101u, "乙二") == 0);
    CHECK(lock_integ_admin_user_get(SID, 101u, name, sizeof(name)) == 0 && strcmp(name, "乙二") == 0);
    CHECK(lock_integ_admin_user_rename(SID, 999u, "无") == LOCK_ACCESS_ERR_NOTFOUND);
    CHECK(lock_integ_admin_user_rename(SID, 101u, " 前导空格") == LOCK_ACCESS_ERR_ARG);

    /* ---- 3) 布置凭据：甲(100): C1/FP3/PIN 654321；乙(101): C2/FP4；C3 未绑定；C4 备用 ---- */
    CHECK(seed_card(C1, 100u) == 0);
    CHECK(seed_card(C2, 101u) == 0);
    CHECK(seed_card(C3, 0u) == 0);
    CHECK(seed_card(C4, 0u) == 0);
    CHECK(seed_fp(3u, 100u) == 0);
    CHECK(seed_fp(4u, 101u) == 0);
    CHECK(lock_integ_admin_pin_set(SID, "654321", 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_pin_set(SID, "654321", 0u) == 0);

    /* 绑定接口：改绑/显式解绑/错误码 */
    CHECK(lock_integ_admin_card_bind(SID, C3, 4u, 100u) == 0);
    CHECK(lock_integ_admin_card_bind(SID, C3, 4u, 0u) == 0);
    CHECK(lock_integ_admin_card_bind(SID, C4, 4u, 999u) == LOCK_ACCESS_ERR_NOTFOUND);
    {
        static const uint8_t CX[4] = { 0xEEu, 0xEEu, 0xEEu, 0xEEu };
        CHECK(lock_integ_admin_card_bind(SID, CX, 4u, 100u) == LOCK_ACCESS_ERR_CARD_NF);
    }
    CHECK(lock_integ_admin_fp_bind(SID, 3u, 0u) == 0);
    CHECK(lock_integ_admin_fp_bind(SID, 3u, 100u) == 0);
    CHECK(lock_integ_admin_fp_bind(SID, 99u, 100u) == LOCK_ACCESS_ERR_FP_NF);
    CHECK(lock_integ_admin_pin_bind(SID, 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_pin_bind(SID, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_pin_bind(SID, 999u) == LOCK_ACCESS_ERR_CONFLICT);

    /* ---- 4) 启用状态本地认证：卡/指纹携带人员号，普通密码不关联人员 ---- */
    CHECK(swipe_card(C1, &ev) == 1);
    CHECK(ev.method == LOCK_EVENT_METHOD_CARD && ev.result == LOCK_EVENT_RESULT_OK);
    CHECK(ev.person_id == 100u && ev.uid_len == 4u && memcmp(ev.uid, C1, 4u) == 0);
    wait_idle();

    CHECK(use_fp(3u, &ev) == 1);
    CHECK(ev.method == LOCK_EVENT_METHOD_FP && ev.result == LOCK_EVENT_RESULT_OK);
    CHECK(ev.person_id == 100u);
    wait_idle();

    CHECK(use_pin("654321", &ev) == 1);
    CHECK(ev.method == LOCK_EVENT_METHOD_PIN && ev.result == LOCK_EVENT_RESULT_OK);
    CHECK(ev.person_id == 0u);
    wait_idle();
    /* 直接构造旧版已绑定快照；不得通过原码、删人、解绑绕过轮换。 */
    s_access.pin_bound_user = 100u;
    CHECK(lock_access_flush(&s_access) == LOCK_ACCESS_OK);
    CHECK(lock_integ_admin_user_delete(SID, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_pin_set(SID, "654321", 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(use_pin("654321", &ev) == 0);
    wait_idle();

    /* ---- 5) 停用甲：全部关联凭据禁止开锁，DENY 事件携带人员号 100 ---- */
    CHECK(lock_integ_admin_user_set_enabled(SID, 100u, 0) == 0);
    CHECK(lock_integ_admin_user_set_enabled(SID, 100u, 0) == 0); /* 同值幂等 */
    CHECK(lock_access_user_exists(&s_access, 100u) == 0);
    CHECK(lock_integ_admin_user_count(SID, &cnt) == 0 && cnt == 3u);
    CHECK(lock_integ_admin_user_next(SID, 0u, &uid_out, name, sizeof(name), &en) == 0);
    CHECK(uid_out == 100u && en == 0 && strcmp(name, "甲") == 0);
    /* 停用后仍可改名 */
    CHECK(lock_integ_admin_user_rename(SID, 100u, "停用甲") == 0);

    CHECK(swipe_card(C1, &ev) == 0);
    CHECK(ev.method == LOCK_EVENT_METHOD_CARD && ev.result == LOCK_EVENT_RESULT_DENY);
    CHECK(ev.person_id == 100u);

    CHECK(use_fp(3u, &ev) == 0);
    CHECK(ev.method == LOCK_EVENT_METHOD_FP && ev.result == LOCK_EVENT_RESULT_DENY);
    CHECK(ev.person_id == 100u);

    CHECK(use_pin("654321", &ev) == 0);
    CHECK(ev.method == LOCK_EVENT_METHOD_PIN && ev.result == LOCK_EVENT_RESULT_DENY);
    CHECK(ev.person_id == 0u);

    /* 乙(101) 与未绑定 C3 不受影响，人员号正确 */
    CHECK(swipe_card(C2, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 101u);
    wait_idle();
    CHECK(use_fp(4u, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 101u);
    wait_idle();
    CHECK(swipe_card(C3, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 0u);
    wait_idle();

    /* ---- 6) 停用保护：DEL、解绑/改绑、绑定到停用人员、同码重设 PIN 均 10 ---- */
    CHECK(lock_integ_admin_user_delete(SID, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_card_bind(SID, C1, 4u, 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_card_bind(SID, C1, 4u, 101u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_fp_bind(SID, 3u, 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_fp_bind(SID, 3u, 101u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_pin_bind(SID, 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_pin_bind(SID, 101u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_card_bind(SID, C4, 4u, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_fp_bind(SID, 4u, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_card_enroll_begin(SID, 100u, 10000u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_fp_enroll_begin(SID, 100u, 10000u) == LOCK_ACCESS_ERR_CONFLICT);
    {
        lock_integ_admin_status_t st;
        lock_integ_admin_status(&st);
        CHECK(st.active == 0u); /* 登记未开始 */
    }
    CHECK(lock_integ_admin_pin_set(SID, "654321", 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_pin_set(SID, "654321", 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_integ_admin_pin_set(SID, "654321", 101u) == LOCK_ACCESS_ERR_CONFLICT);
    /* 原绑定、状态、密码不变 */
    CHECK(lock_access_user_find(&s_access, 100u)->status == LOCK_ACCESS_PERSON_DISABLED);
    {
        uint32_t u = 0u;
        CHECK(lock_access_card_lookup(&s_access, C1, 4u, &u) == 1 && u == 100u);
        CHECK(lock_access_fp_lookup(&s_access, 3u, &u) == 1 && u == 100u);
        CHECK(lock_access_pin_bound_user(&s_access) == 100u);
    }
    /* 更换有效新码（未绑定）允许：旧码失效，新码可开锁且人员号为 0 */
    CHECK(lock_integ_admin_pin_set(SID, "112233", 0u) == 0);
    CHECK(use_pin("654321", &ev) == 0);
    CHECK(ev.result == LOCK_EVENT_RESULT_DENY && ev.person_id == 0u);
    CHECK(use_pin("112233", &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 0u);
    wait_idle();

    /* 重新启用甲：改名生效、原卡/指纹绑定保留并恢复开锁 */
    CHECK(lock_integ_admin_user_set_enabled(SID, 100u, 1) == 0);
    memset(name, 0, sizeof(name));
    CHECK(lock_integ_admin_user_get(SID, 100u, name, sizeof(name)) == 0 &&
          strcmp(name, "停用甲") == 0);
    CHECK(swipe_card(C1, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 100u);
    wait_idle();
    CHECK(use_fp(3u, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 100u);
    wait_idle();

    /* ---- 7) 凭据独立性：启用状态下删除甲，卡 C1 变未绑定仍可用；其它卡不受影响 ---- */
    CHECK(lock_integ_admin_user_delete(SID, 100u) == 0);
    CHECK(lock_access_user_find(&s_access, 100u) == NULL);
    CHECK(lock_integ_admin_user_delete(SID, 100u) == LOCK_ACCESS_ERR_NOTFOUND);
    CHECK(swipe_card(C1, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 0u);
    wait_idle();
    CHECK(swipe_card(C2, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 101u);
    wait_idle();

    /* ---- 8) 持久化：改名 + 停用写入 store，重启后恢复并继续拒绝开锁 ---- */
    CHECK(lock_integ_admin_user_add(SID, 200u, "持久") == 0);
    CHECK(lock_integ_admin_user_rename(SID, 200u, "持久改名") == 0);
    CHECK(seed_card(C5, 200u) == 0);
    CHECK(seed_fp(5u, 200u) == 0);
    CHECK(lock_integ_admin_user_set_enabled(SID, 200u, 0) == 0);

    reboot_keep_store();
    memset(name, 0, sizeof(name));
    CHECK(lock_integ_admin_user_get(SID, 200u, name, sizeof(name)) == 0);
    CHECK(strcmp(name, "持久改名") == 0);
    CHECK(lock_integ_admin_user_get(SID, 101u, name, sizeof(name)) == 0 &&
          strcmp(name, "乙二") == 0);
    CHECK(lock_integ_admin_user_next(SID, 102u, &uid_out, name, sizeof(name), &en) == 0);
    CHECK(uid_out == 200u && en == 0 && strcmp(name, "持久改名") == 0);
    CHECK(swipe_card(C5, &ev) == 0);
    CHECK(ev.result == LOCK_EVENT_RESULT_DENY && ev.person_id == 200u);
    CHECK(use_fp(5u, &ev) == 0);
    CHECK(ev.result == LOCK_EVENT_RESULT_DENY && ev.person_id == 200u);
    /* 重启后重新启用 → 卡与指纹绑定仍有效 */
    CHECK(lock_integ_admin_user_set_enabled(SID, 200u, 1) == 0);
    CHECK(swipe_card(C5, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 200u);
    wait_idle();
    CHECK(use_fp(5u, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 200u);
    wait_idle();

    /* ---- 9) 存储写失败保护：返回 -5，回滚旧快照，不报成功 ---- */
    reboot_keep_store();
    CHECK(lock_integ_admin_user_count(SID, &cnt) == 0 && cnt == 3u);
    sim_store_fail_writes(1);
    rc = lock_integ_admin_user_add(SID, 300u, "失败");
    CHECK(rc == LOCK_ACCESS_ERR_STORE);
    rc = lock_integ_admin_user_rename(SID, 101u, "不该生效");
    CHECK(rc == LOCK_ACCESS_ERR_STORE);
    rc = lock_integ_admin_user_set_enabled(SID, 101u, 0); /* 编号 101：停用 */
    CHECK(rc == LOCK_ACCESS_ERR_STORE);
    rc = lock_integ_admin_card_bind(SID, C2, 4u, 0u);
    CHECK(rc == LOCK_ACCESS_ERR_STORE);
    rc = lock_integ_admin_fp_bind(SID, 4u, 0u);
    CHECK(rc == LOCK_ACCESS_ERR_STORE);
    rc = lock_integ_admin_pin_bind(SID, 101u);
    CHECK(rc == LOCK_ACCESS_ERR_CONFLICT);
    sim_store_fail_writes(0);
    CHECK(lock_integ_admin_user_get(SID, 300u, name, sizeof(name)) == LOCK_ACCESS_ERR_NOTFOUND);
    CHECK(lock_integ_admin_user_get(SID, 101u, name, sizeof(name)) == 0 &&
          strcmp(name, "乙二") == 0);
    CHECK(lock_access_user_exists(&s_access, 101u) == 1);
    {
        uint32_t u = 0u;
        CHECK(lock_access_card_lookup(&s_access, C2, 4u, &u) == 1 && u == 101u);
        CHECK(lock_access_fp_lookup(&s_access, 4u, &u) == 1 && u == 101u);
    }
    /* 恢复写后同样操作成功 */
    CHECK(lock_integ_admin_user_add(SID, 300u, "恢复") == 0);
    CHECK(lock_integ_admin_card_bind(SID, C2, 4u, 0u) == 0);
    CHECK(lock_integ_admin_fp_bind(SID, 4u, 0u) == 0);
    reboot_keep_store();
    CHECK(lock_integ_admin_user_get(SID, 300u, name, sizeof(name)) == 0 && strcmp(name, "恢复") == 0);
    CHECK(swipe_card(C2, &ev) == 1);
    CHECK(ev.result == LOCK_EVENT_RESULT_OK && ev.person_id == 0u);

    printf("test_people_integ: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_fails, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
