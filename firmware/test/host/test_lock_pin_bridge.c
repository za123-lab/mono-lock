/*
 * test_lock_pin_bridge.c — Agent 03「L2 密码策略接入」联合测试（真实 02 接口，非内存替身）。
 *
 * 链接当前 main 的真实实现：02 firmware/src/app/lock_access.c、03 lock_pin_policy.c、
 * 主机文件存储适配 sim_store.c，以及被测适配层 lock_pin_bridge.c。用真实 lock_access 的
 * policy_store/policy_load/temp_consume 完整策略快照落盘，覆盖 docs/27 §4 B1～B4 与 docs/30 L2：
 *   - 普通码 6 位精确匹配（前导零保留）；虚位默认关闭、开启后仅对普通码做窗口匹配；
 *   - 临时码一次/指定次数/不限次；截止秒-1 允许、截止秒拒绝、未对时/回退拒绝，普通码仍可用；
 *   - 有限次「先经 02 落盘核销成功，再 confirm 授权」；持久化写失败不放行、不 confirm、不计失败；
 *   - 次数耗尽项删除、重启不复活；按 ref 撤销立即失效、重启不复活；防窥设置随快照重启恢复；
 *   - 开锁窗口内/本地锁定中不匹配、不续期、不计失败，保留 01 的 lock_auth 语义。
 *
 * 仅用虚构凭据，不落盘明文：临时码用 02 lock_access_pin_digest 生成不可逆校验值。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "lock_pin_bridge.h"
#include "sim_store.h"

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

#define T0 1700000000u

/* 状态文件放在 build 目录（脚本已确保存在）；每个用例使用独立文件避免互相污染。 */
#define STATE_DIR "firmware/build/native/"

/* ---------------- 可注入写失败的 02 文件存储包装 ---------------- */

typedef struct
{
    lock_access_store_t inner; /* 真实 sim_store 回调 */
    int fail_write;            /* 1 = 模拟落盘失败（读不受影响） */
} failing_store_t;

static int fst_read(void *ctx, char *buf, uint32_t cap, uint32_t *out_len)
{
    failing_store_t *f = (failing_store_t *)ctx;
    return f->inner.read(f->inner.ctx, buf, cap, out_len);
}

static int fst_write(void *ctx, const char *buf, uint32_t len)
{
    failing_store_t *f = (failing_store_t *)ctx;
    if (f->fail_write != 0) { return -1; } /* 未知/失败写入：保留旧快照 */
    return f->inner.write(f->inner.ctx, buf, len);
}

/* ---------------- 环境：02 实例 + 03 实例 + 适配层 ---------------- */

typedef struct
{
    sim_store_ctx_t     sc;
    lock_access_store_t base;
    failing_store_t     fs;
    lock_access_store_t backend; /* read/write = fst_*，ctx = &fs */
    lock_access_t       acc;
    lock_pin_policy_t   pol;
    lock_pin_bridge_t   br;
} env_t;

static void state_cleanup(const char *path)
{
    char tmp[600];
    (void)remove(path);
    (void)snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    (void)remove(tmp);
}

static void env_open(env_t *e, const char *path, int fresh)
{
    if (fresh != 0) { state_cleanup(path); }
    sim_store_init(&e->sc, path);
    sim_store_bind(&e->sc, &e->base);
    e->fs.inner = e->base;
    e->fs.fail_write = 0;
    e->backend.read = fst_read;
    e->backend.write = fst_write;
    e->backend.ctx = &e->fs;

    CHECK(lock_access_init(&e->acc, &e->backend) == LOCK_ACCESS_OK);
    lock_pin_policy_init(&e->pol, 0);
    lock_pin_bridge_init(&e->br, &e->pol, &e->acc);
    CHECK(lock_pin_bridge_load(&e->br) == 0);
}

/* 模拟掉电重启：用同一 store 重新 init，02 从文件恢复完整快照，03 再 import。 */
static void env_restart(env_t *e)
{
    CHECK(lock_access_init(&e->acc, &e->backend) == LOCK_ACCESS_OK);
    lock_pin_policy_init(&e->pol, 0);
    lock_pin_bridge_init(&e->br, &e->pol, &e->acc);
    CHECK(lock_pin_bridge_load(&e->br) == 0);
}

static lock_pin_clock_t clk(uint32_t sec, int trusted)
{
    lock_pin_clock_t c;
    c.unix_sec = sec;
    c.trusted = (uint8_t)((trusted != 0) ? 1u : 0u);
    return c;
}

static uint8_t digits_of(const char *s, uint8_t *out, uint8_t cap)
{
    uint8_t n = 0u;
    size_t len = strlen(s);
    size_t i;

    for (i = 0u; (i < len) && (n < cap); i++)
    {
        if ((s[i] >= '0') && (s[i] <= '9')) { out[n++] = (uint8_t)(s[i] - '0'); }
    }
    return n;
}

static lock_pin_auth_decision_t do_auth(env_t *e, const char *pin, const lock_pin_clock_t *c,
                                        const lock_auth_t *auth, uint32_t now,
                                        lock_pin_bridge_result_t *out)
{
    uint8_t d[32];
    uint8_t n = digits_of(pin, d, (uint8_t)sizeof(d));
    return lock_pin_bridge_authenticate(&e->br, d, n, c, auth, now, out);
}

static lock_pin_temp_status_t do_add(env_t *e, const char *pin, uint32_t expire, uint16_t max_uses,
                                     const lock_pin_clock_t *c, lock_pin_temp_view_t *created)
{
    uint8_t d[8];
    uint8_t n = digits_of(pin, d, (uint8_t)sizeof(d));
    lock_access_rc_t rc = LOCK_ACCESS_OK;
    lock_pin_temp_status_t st = lock_pin_bridge_temp_add(&e->br, d, n, expire, max_uses, c,
                                                         created, &rc);
    CHECK(rc == LOCK_ACCESS_OK);
    return st;
}

/* 只读探针：用同一 store 新建 02 实例读取已落盘的某 ref 剩余次数（0=不存在，1=找到）。 */
static int probe_left(const lock_access_store_t *backend, const char *ref, uint8_t *out_left)
{
    lock_access_t a;
    lock_access_policy_snapshot_t s;
    uint8_t i;

    if (lock_access_init(&a, backend) != LOCK_ACCESS_OK) { return -1; }
    if (lock_access_policy_load(&a, &s) != LOCK_ACCESS_OK) { return -1; }
    for (i = 0u; i < s.count; i++)
    {
        if (strcmp(s.items[i].ref, ref) == 0)
        {
            if (out_left != NULL) { *out_left = s.items[i].left; }
            return 1;
        }
    }
    return 0;
}

/* ============================ 用例 ============================ */

/* 普通码前导零 + 虚位默认关闭。 */
static void test_normal_leading_zero_and_peek_default(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_normal.dat";
    lock_pin_bridge_result_t r;
    lock_pin_clock_t c = clk(T0, 1);
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u }; /* "000123" */

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);

    /* 前导零精确匹配：若被截成 123 将因长度不足而拒绝。 */
    CHECK(do_auth(&e, "000123", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.granted == 1u && r.count_failure == 0u);
    CHECK(do_auth(&e, "000124", &c, NULL, 1100u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.granted == 0u && r.count_failure == 1u); /* 一次提交只记一次失败 */

    /* 虚位默认关闭：7..16 位混串直接拒绝。 */
    CHECK(lock_pin_policy_peek(&e.pol) == 0);
    CHECK(do_auth(&e, "1200012345", &c, NULL, 1200u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_PEEK_DISABLED);

    state_cleanup(path);
}

/* B1：一次码用一次、再用拒绝、重启后仍拒绝。 */
static void test_b1_one_time_and_restart(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_b1.dat";
    lock_pin_bridge_result_t r;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);

    CHECK(do_add(&e, "445566", T0 + 3600u, 1u, &c, &created) == LOCK_PIN_TEMP_OK);
    /* 第一次：有限次 → 先落盘核销再授权。 */
    CHECK(do_auth(&e, "445566", &c, NULL, 2000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.granted == 1u && r.store_error == 0u);
    CHECK(r.left_before == 1u && r.left_after == 0u);
    CHECK(lock_pin_policy_count(&e.pol) == 0u); /* 耗尽即删除 */

    /* 再用：拒绝。 */
    CHECK(do_auth(&e, "445566", &c, NULL, 2100u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.granted == 0u && r.count_failure == 1u);

    /* 重启后同码仍拒绝（耗尽项不复活）。 */
    env_restart(&e);
    CHECK(do_auth(&e, "445566", &c, NULL, 2200u, &r) == LOCK_PIN_AUTH_DENIED);

    state_cleanup(path);
}

/* B2：截止秒-1 允许、截止秒拒绝、未对时/回退拒绝，普通码失信仍可用。 */
static void test_b2_time_boundaries_and_trust(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_b2.dat";
    lock_pin_bridge_result_t r;
    lock_pin_temp_view_t created;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };
    lock_pin_clock_t ok = clk(T0 + 99u, 1);
    lock_pin_clock_t c0 = clk(T0, 1);
    lock_pin_clock_t c100 = clk(T0 + 100u, 1);
    lock_pin_clock_t c50 = clk(T0 + 50u, 0);

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);
    CHECK(do_add(&e, "246810", T0 + 100u, 0u, &c0, &created) == LOCK_PIN_TEMP_OK);

    /* 截止秒前 1 秒：允许（不限次）。 */
    CHECK(do_auth(&e, "246810", &ok, NULL, 3000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(r.granted == 1u);
    /* 恰好截止：拒绝。 */
    CHECK(do_auth(&e, "246810", &c100, NULL, 3100u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_EXPIRED);
    /* 未对时（trusted=0）：拒绝临时码。 */
    CHECK(do_auth(&e, "246810", &c50, NULL, 3200u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_TIME_UNTRUSTED);
    /* 失信期间普通码仍可用。 */
    CHECK(do_auth(&e, "000123", &c50, NULL, 3300u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.granted == 1u);

    state_cleanup(path);
}

/* B3：两次码第三次拒绝、不限次可重复、按 ref 撤销立即失效、重启不复活。 */
static void test_b3_finite_unlimited_del(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_b3.dat";
    lock_pin_bridge_result_t r;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t finite;
    lock_pin_temp_view_t unl;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };
    lock_access_rc_t src = LOCK_ACCESS_OK;

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);

    /* 前导零临时码，两次。 */
    CHECK(do_add(&e, "001122", T0 + 3600u, 2u, &c, &finite) == LOCK_PIN_TEMP_OK);
    CHECK(do_auth(&e, "001122", &c, NULL, 4000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 2u && r.left_after == 1u && r.granted == 1u);
    CHECK(do_auth(&e, "001122", &c, NULL, 4100u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u && r.granted == 1u);
    CHECK(do_auth(&e, "001122", &c, NULL, 4200u, &r) == LOCK_PIN_AUTH_DENIED); /* 第三次拒绝 */

    /* 不限次可重复。 */
    CHECK(do_add(&e, "975310", T0 + 3600u, 0u, &c, &unl) == LOCK_PIN_TEMP_OK);
    CHECK(do_auth(&e, "975310", &c, NULL, 4300u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(do_auth(&e, "975310", &c, NULL, 4400u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(do_auth(&e, "975310", &c, NULL, 4500u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);

    /* 按 ref 撤销，立即失效。 */
    CHECK(lock_pin_bridge_temp_del(&e.br, unl.ref, &src) == LOCK_PIN_TEMP_OK);
    CHECK(src == LOCK_ACCESS_OK);
    CHECK(do_auth(&e, "975310", &c, NULL, 4600u, &r) == LOCK_PIN_AUTH_DENIED);

    /* 重启：撤销项不复活。 */
    env_restart(&e);
    CHECK(do_auth(&e, "975310", &c, NULL, 4700u, &r) == LOCK_PIN_AUTH_DENIED);

    state_cleanup(path);
}

/* B4：虚位开启对普通码 7..16 位窗口匹配；超长整串拒绝；不匹配临时码；防窥重启恢复。 */
static void test_b4_peek(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_b4.dat";
    lock_pin_bridge_result_t r;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_set_peek(&e.br, 1) == 0); /* 管理开启并落盘 */

    /* 10 位混串含普通码 "000123"（位置 2..7）：命中。 */
    CHECK(do_auth(&e, "1200012345", &c, NULL, 5000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.granted == 1u);
    /* 16 位混串命中。 */
    CHECK(do_auth(&e, "0001230001230001", &c, NULL, 5100u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.granted == 1u);
    /* 17 位：超长整串拒绝。 */
    CHECK(do_auth(&e, "00012300012300011", &c, NULL, 5200u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_BAD_INPUT);

    /* 含临时码但非普通码的混串：不对临时码做子串匹配，拒绝。 */
    CHECK(do_add(&e, "445566", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(do_auth(&e, "445566", &c, NULL, 5300u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(do_auth(&e, "994455669", &c, NULL, 5400u, &r) == LOCK_PIN_AUTH_DENIED);

    /* 重启：防窥仍开启（随 02 完整快照恢复）。 */
    env_restart(&e);
    CHECK(lock_pin_policy_peek(&e.pol) == 1);
    CHECK(do_auth(&e, "1200012345", &c, NULL, 5500u, &r) == LOCK_PIN_AUTH_NORMAL);

    state_cleanup(path);
}

/* 持久化写失败：有限码不放行、不 confirm、不计失败、内存与磁盘保持旧余量；恢复后可重试。 */
static void test_write_failure_no_grant(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_wf.dat";
    lock_pin_bridge_result_t r;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t view;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };
    uint8_t disk_left = 0u;

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);
    CHECK(do_add(&e, "112233", T0 + 3600u, 2u, &c, &created) == LOCK_PIN_TEMP_OK);

    /* 注入写入失败。 */
    e.fs.fail_write = 1;
    CHECK(do_auth(&e, "112233", &c, NULL, 6000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.granted == 0u && r.store_error == 1u && r.count_failure == 0u); /* 不放行、不计密码失败 */
    CHECK(lock_pin_policy_get(&e.pol, 0u, &view) == 1 && view.left == 2u);   /* 内存未扣 */
    CHECK(probe_left(&e.backend, created.ref, &disk_left) == 1 && disk_left == 2u); /* 磁盘未扣 */

    /* 恢复写入：可重试并成功核销。 */
    e.fs.fail_write = 0;
    CHECK(do_auth(&e, "112233", &c, NULL, 6100u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.granted == 1u && r.left_before == 2u && r.left_after == 1u);
    CHECK(probe_left(&e.backend, created.ref, &disk_left) == 1 && disk_left == 1u);

    /* 重启后剩余 1 次，再用一次后耗尽不复活。 */
    env_restart(&e);
    CHECK(do_auth(&e, "112233", &c, NULL, 6200u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u && r.granted == 1u);
    env_restart(&e);
    CHECK(do_auth(&e, "112233", &c, NULL, 6300u, &r) == LOCK_PIN_AUTH_DENIED);

    state_cleanup(path);
}

/* 开锁窗口内/本地锁定中：不匹配、不续期、不计失败（保留 01 lock_auth 语义）。 */
static void test_unlock_window_and_lockout(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_gate.dat";
    lock_pin_bridge_result_t r;
    lock_pin_clock_t c = clk(T0, 1);
    lock_auth_t auth;
    int i;

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    {
        const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };
        CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);
    }

    /* 先成功一次进入开锁窗口。 */
    lock_auth_init(&auth, 1000u);
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 1, 1000u) == 1);
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_UNLOCKED);
    /* 窗口内再提交：忽略、不续期、不计失败。 */
    CHECK(do_auth(&e, "000123", &c, &auth, 1500u, &r) == LOCK_PIN_AUTH_IGNORED_UNLOCKED);
    CHECK(r.granted == 0u && r.count_failure == 0u);

    /* 推进到回锁（5 s 窗口到期，tick 返回 1=回锁）后再制造连续 5 次失败进入锁定。 */
    CHECK(lock_auth_tick(&auth, 7000u) == 1);
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_IDLE);
    for (i = 0; i < 5; i++)
    {
        (void)lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 0, 7100u + (uint32_t)i);
    }
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_LOCKOUT);
    /* 锁定中提交：忽略、不计失败。 */
    CHECK(do_auth(&e, "000123", &c, &auth, 7200u, &r) == LOCK_PIN_AUTH_IGNORED_LOCKED);
    CHECK(r.granted == 0u && r.count_failure == 0u);

    state_cleanup(path);
}

/* ================= 独立验收整改回归 ================= */

/* 持久模式约束：未绑定 store 或 store 无 write 回调时，有限码不得授权（对齐独立探针
 * probe.log「missing store: granted=1」缺陷）。普通码/不限次码不受影响，随后恢复后端可正常核销。 */
static void test_persist_not_ready_blocks_finite(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_persist_ready.dat";
    lock_pin_bridge_result_t r;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t view;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };
    lock_access_store_t ro;

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);
    CHECK(do_add(&e, "445566", T0 + 3600u, 1u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(lock_pin_policy_count(&e.pol) == 1u);

    /* 断开持久化后端：有限码匹配仍成立，但未持久化就绪 → 不授权、不扣次。 */
    e.acc.store = NULL;
    CHECK(do_auth(&e, "445566", &c, NULL, 2000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.granted == 0u && r.store_error == 1u && r.count_failure == 0u);
    CHECK(lock_pin_policy_count(&e.pol) == 1u);
    CHECK(lock_pin_policy_get(&e.pol, 0u, &view) == 1 && view.left == 1u);

    /* 有 store 但缺 write 回调：同样不授权。 */
    ro = e.base;
    ro.write = NULL;
    e.acc.store = &ro;
    CHECK(do_auth(&e, "445566", &c, NULL, 2100u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.granted == 0u && r.store_error == 1u);
    CHECK(lock_pin_policy_count(&e.pol) == 1u);

    /* 恢复真实后端：可正常核销一次（证明此前并未被误扣）。 */
    e.acc.store = &e.backend;
    CHECK(do_auth(&e, "445566", &c, NULL, 2200u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.granted == 1u && r.left_before == 1u && r.left_after == 0u);
    CHECK(lock_pin_policy_count(&e.pol) == 0u);

    /* 重启后同一码仍拒绝（核销确已落盘）。 */
    env_restart(&e);
    CHECK(do_auth(&e, "445566", &c, NULL, 2300u, &r) == LOCK_PIN_AUTH_DENIED);

    state_cleanup(path);
}

/* 创建/删除双返回值：业务状态(status) + 持久化结果(store_rc)；单一业务结果用
 * lock_pin_bridge_temp_succeeded() 判定。覆盖正常、03 业务错误、写失败（回滚）。 */
static void test_temp_add_del_double_return(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_double_ret.dat";
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t v_ok;
    lock_pin_temp_view_t v_fail;
    lock_access_rc_t src = LOCK_ACCESS_OK;
    lock_pin_temp_status_t st;
    uint8_t d[8];
    uint8_t n;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);

    /* 正常创建：两个返回值均成功，单一业务结果为真。 */
    n = digits_of("445566", d, (uint8_t)sizeof(d));
    st = lock_pin_bridge_temp_add(&e.br, d, n, T0 + 3600u, 1u, &c, &v_ok, &src);
    CHECK(st == LOCK_PIN_TEMP_OK && src == LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_temp_succeeded(st, src) == 1);
    CHECK(lock_pin_policy_count(&e.pol) == 1u);

    /* 写失败：status 仍是 03 成功，但 store_rc 失败；单一业务结果为假，已回滚（记录数不变）。 */
    e.fs.fail_write = 1;
    n = digits_of("445577", d, (uint8_t)sizeof(d));
    st = lock_pin_bridge_temp_add(&e.br, d, n, T0 + 3600u, 1u, &c, &v_fail, &src);
    CHECK(st == LOCK_PIN_TEMP_OK && src != LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_temp_succeeded(st, src) == 0);
    CHECK(lock_pin_policy_count(&e.pol) == 1u); /* 回滚：仍只有第一条 */
    e.fs.fail_write = 0;

    /* 03 业务错误（重复临时码）：status 非 OK，store_rc 未触发，单一业务结果为假。 */
    n = digits_of("445566", d, (uint8_t)sizeof(d));
    src = LOCK_ACCESS_OK;
    st = lock_pin_bridge_temp_add(&e.br, d, n, T0 + 3600u, 1u, &c, &v_fail, &src);
    CHECK(st == LOCK_PIN_TEMP_ERR_DUPLICATE_TEMP && src == LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_temp_succeeded(st, src) == 0);
    CHECK(lock_pin_policy_count(&e.pol) == 1u);

    /* 删除写失败：删除不生效（记录仍在）。 */
    e.fs.fail_write = 1;
    src = LOCK_ACCESS_OK;
    st = lock_pin_bridge_temp_del(&e.br, v_ok.ref, &src);
    CHECK(st == LOCK_PIN_TEMP_OK && src != LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_temp_succeeded(st, src) == 0);
    CHECK(lock_pin_policy_count(&e.pol) == 1u);
    e.fs.fail_write = 0;

    /* 删除成功：两个返回值均成功。 */
    src = LOCK_ACCESS_OK;
    st = lock_pin_bridge_temp_del(&e.br, v_ok.ref, &src);
    CHECK(st == LOCK_PIN_TEMP_OK && src == LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_temp_succeeded(st, src) == 1);
    CHECK(lock_pin_policy_count(&e.pol) == 0u);

    state_cleanup(path);
}

/* 工作区重入保护与错误恢复：busy 时 load/sync 返回 STATE 且不破坏工作区，复位后恢复正常。
 * 同时确认转换工作区已内置于 bridge（两份快照不再落栈）。 */
static void test_workspace_reentrancy_recovery(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_ws.dat";
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);
    CHECK(do_add(&e, "445566", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);

    /* 工作区应内嵌于 bridge 结构（两份快照），避免每调用约 3.9 KB 栈。 */
    CHECK(sizeof(lock_pin_bridge_t) >= (2u * sizeof(lock_pin_policy_snapshot_t)));

    CHECK(e.br.ws_busy == 0u);
    /* 模拟重入：工作区被占用时，load/sync 明确返回 STATE，不改动数据。 */
    e.br.ws_busy = 1u;
    CHECK(lock_pin_bridge_sync_store(&e.br, NULL) == LOCK_ACCESS_ERR_STATE);
    CHECK(lock_pin_bridge_load(&e.br) == (int)LOCK_ACCESS_ERR_STATE);
    CHECK(lock_pin_policy_count(&e.pol) == 1u); /* 数据未被破坏 */

    /* 复位后可恢复：连续多次 load/sync 正确（嵌套/重复调用安全）。 */
    e.br.ws_busy = 0u;
    CHECK(lock_pin_bridge_load(&e.br) == 0);
    CHECK(lock_pin_policy_count(&e.pol) == 1u);
    CHECK(lock_pin_bridge_sync_store(&e.br, NULL) == LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_load(&e.br) == 0);
    CHECK(lock_pin_bridge_sync_store(&e.br, NULL) == LOCK_ACCESS_OK);

    state_cleanup(path);
}

/* B 补齐：临时码列表/按索引详情/清空桥接（落盘 + 写失败回滚）。 */
static void test_temp_list_get_clear(void)
{
    env_t e;
    const char *path = STATE_DIR "bridge_list_clear.dat";
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t a;
    lock_pin_temp_view_t b;
    lock_pin_temp_view_t c3;
    lock_pin_temp_view_t gv;
    const uint8_t pin[6] = { 0u, 0u, 0u, 1u, 2u, 3u };

    env_open(&e, path, 1);
    lock_access_admin_set_online(&e.acc, 1);
    CHECK(lock_access_pin_set(&e.acc, pin, 6u, 0u) == LOCK_ACCESS_OK);

    /* 三个临时码：有限 2 次、不限次、40 秒后过期。 */
    CHECK(do_add(&e, "111111", T0 + 3600u, 2u, &c, &a) == LOCK_PIN_TEMP_OK);
    CHECK(do_add(&e, "222222", T0 + 3600u, 0u, &c, &b) == LOCK_PIN_TEMP_OK);
    CHECK(do_add(&e, "333333", T0 + 40u, 1u, &c, &c3) == LOCK_PIN_TEMP_OK);

    /* 列表数量与按创建顺序详情：字段与创建一致（视图仅四字段，无校验值）。 */
    CHECK(lock_pin_bridge_temp_count(&e.br, &c) == 3u);
    CHECK(lock_pin_bridge_temp_get(&e.br, &c, 0u, &gv) == 1);
    CHECK(strcmp(gv.ref, a.ref) == 0);
    CHECK(gv.expire_sec == (T0 + 3600u) && gv.max_uses == 2u && gv.left == 2u);
    CHECK(lock_pin_bridge_temp_get(&e.br, &c, 1u, &gv) == 1);
    CHECK(strcmp(gv.ref, b.ref) == 0);
    CHECK(gv.max_uses == 0u && gv.left == 0u); /* 不限次：0/0 */
    CHECK(lock_pin_bridge_temp_get(&e.br, &c, 2u, &gv) == 1);
    CHECK(strcmp(gv.ref, c3.ref) == 0);
    CHECK(lock_pin_bridge_temp_get(&e.br, &c, 3u, &gv) == 0); /* 越界返回 0 */

    /* 时间推进到第三条过期后：列表自动清理过期项（内存视图），仅剩两项。 */
    {
        lock_pin_clock_t c50 = clk(T0 + 50u, 1);
        CHECK(lock_pin_bridge_temp_count(&e.br, &c50) == 2u);
        CHECK(lock_pin_bridge_temp_get(&e.br, &c50, 2u, &gv) == 0);
    }

    /* 清空 CLR：落盘成功，内存与 02 持久快照均为空，重启后仍为空。 */
    CHECK(lock_pin_bridge_temp_clear(&e.br) == LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_temp_count(&e.br, &c) == 0u);
    {
        lock_access_t a2;
        lock_access_policy_snapshot_t disk;
        CHECK(lock_access_init(&a2, &e.backend) == LOCK_ACCESS_OK);
        CHECK(lock_access_policy_load(&a2, &disk) == LOCK_ACCESS_OK);
        CHECK(disk.count == 0u);
    }
    env_restart(&e);
    CHECK(lock_pin_bridge_temp_count(&e.br, &c) == 0u);

    /* 重启后 admin_online 不序列化（归 0）：管理写操作需重新置在线。 */
    lock_access_admin_set_online(&e.acc, 1);

    /* 写失败：清空不生效（从 02 回滚旧快照），记录保留。 */
    CHECK(do_add(&e, "444444", T0 + 3600u, 1u, &c, &a) == LOCK_PIN_TEMP_OK);
    CHECK(do_add(&e, "555555", T0 + 3600u, 1u, &c, &b) == LOCK_PIN_TEMP_OK);
    e.fs.fail_write = 1;
    CHECK(lock_pin_bridge_temp_clear(&e.br) != LOCK_ACCESS_OK);
    CHECK(lock_pin_bridge_temp_count(&e.br, &c) == 2u);
    e.fs.fail_write = 0;

    state_cleanup(path);
}

int main(void)
{
    printf("test_lock_pin_bridge: 02×03 真实接口联合测试（B1~B4 + 写失败 + 重启 + 整改回归）\n");
    test_normal_leading_zero_and_peek_default();
    test_b1_one_time_and_restart();
    test_b2_time_boundaries_and_trust();
    test_b3_finite_unlimited_del();
    test_b4_peek();
    test_write_failure_no_grant();
    test_unlock_window_and_lockout();
    /* 独立验收整改回归 */
    test_persist_not_ready_blocks_finite();
    test_temp_add_del_double_return();
    test_workspace_reentrancy_recovery();
    test_temp_list_get_clear(); /* B 补齐：临时码列表/详情/清空 */

    printf("test_lock_pin_bridge: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    printf("B1: one-time temp consumed once; reuse/restart denied\n");
    printf("B2: expire-1 allowed; expire/unsynced denied; normal works when untrusted\n");
    printf("B3: finite 2-use 3rd denied; unlimited repeat; ref revoke persists across restart\n");
    printf("B4: peek off rejects; on matches 7..16 normal windows; temp not substring; 17 rejected; peek restored\n");
    printf("L2-writefail: consume save-fail preserves memory+disk, no grant/no failure, retry ok\n");
    printf("L2-gate: unlock window / lockout ignore, no failure count (lock_auth semantics kept)\n");
    printf("QA-fix: no-store/no-write store blocks finite (granted=0,store_error=1); restore then consume ok\n");
    printf("QA-fix: temp_add/del double-return checked via helper; write-fail rolls back; delete fail keeps code\n");
    printf("QA-fix: workspace embedded (snapshots off-stack); reentrancy returns STATE; recovery ok\n");
    return (g_failures == 0) ? 0 : 1;
}
