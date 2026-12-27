/*
 * test_lock_pin_policy.c — Agent 03 临时密码与虚位密码策略独立主机测试。
 *
 * 覆盖 docs/27 §4 B1～B4 及持久化/两阶段扣次/失败计次/输入上限：
 *   - 普通码 6 位精确匹配（含前导零）与虚位默认关闭/显式开启；
 *   - 临时码一次/指定次数/不限次数、32 条上限、ref 管理、重复拒绝；
 *   - 截止秒-1/截止秒/未对时/时间回退拒绝临时码，普通码仍可用；
 *   - 有限次数两阶段：先导出待扣余量保存，保存成功 confirm 后才授权；
 *   - 一次提交只返回一次结果/一次失败，虚位窗口不产生多次失败；
 *   - 与 key_input 联动的 16 位缓冲与 KI_EV_FULL 忽略多余键。
 *
 * 仅使用测试替身与虚构凭据：校验器为带盐哈希替身，不落盘明文；随机源由测试注入。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "lock_pin_policy.h"
#include "lock_pin_limits.h"
#include "lock_auth.h"
#include "lock_deadline.h"
#include "key_input.h"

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

/* ---------------- 测试替身：带盐校验器（仅主机测试，不含明文） ---------------- */

typedef struct
{
    uint32_t salt;
    int generate_calls;
    int verify_calls;
    int fail_generate;
} test_verifier_t;

static uint64_t tv_mix(uint32_t salt, const uint8_t *digits, uint8_t len)
{
    uint64_t h = 1469598103934665603ULL ^ ((uint64_t)salt * 1099511628211ULL);
    uint8_t i;

    for (i = 0u; i < len; i++)
    {
        h ^= (uint64_t)digits[i] + 0x31ULL;
        h *= 1099511628211ULL;
        h ^= (h >> 29);
    }
    h ^= (uint64_t)len;
    h *= 1099511628211ULL;
    return h;
}

static int test_generate(void *ctx, const uint8_t *digits, uint8_t len,
                         lock_pin_verifier_t *out)
{
    test_verifier_t *vc = (test_verifier_t *)ctx;
    uint64_t h;
    uint8_t i;

    if ((vc == NULL) || (out == NULL) || (digits == NULL))
    {
        return 0;
    }
    vc->generate_calls++;
    if (vc->fail_generate != 0)
    {
        return 0;
    }
    vc->salt++;
    h = tv_mix(vc->salt, digits, len);
    for (i = 0u; i < LOCK_PIN_POLICY_VERIFIER_BYTES; i++)
    {
        out->bytes[i] = 0u;
    }
    for (i = 0u; i < 4u; i++)
    {
        out->bytes[i] = (uint8_t)((vc->salt >> (8u * i)) & 0xFFu);
        out->bytes[4u + i] = (uint8_t)((h >> (8u * i)) & 0xFFu);
    }
    out->bytes[8] = (uint8_t)((h >> 32) & 0xFFu);
    out->bytes[9] = (uint8_t)((h >> 40) & 0xFFu);
    out->bytes[10] = (uint8_t)((h >> 48) & 0xFFu);
    out->bytes[11] = (uint8_t)((h >> 56) & 0xFFu);
    return 1;
}

static int test_verify(void *ctx, const lock_pin_verifier_t *verifier,
                       const uint8_t *digits, uint8_t len)
{
    test_verifier_t *vc = (test_verifier_t *)ctx;
    uint32_t salt;
    uint64_t h;
    uint8_t i;

    if ((vc == NULL) || (verifier == NULL) || (digits == NULL))
    {
        return 0;
    }
    vc->verify_calls++;
    if ((len < (uint8_t)LOCK_PIN_MIN_LEN) || (len > (uint8_t)LOCK_PIN_MAX_LEN))
    {
        return 0;
    }
    salt = (uint32_t)verifier->bytes[0] |
           ((uint32_t)verifier->bytes[1] << 8) |
           ((uint32_t)verifier->bytes[2] << 16) |
           ((uint32_t)verifier->bytes[3] << 24);
    h = tv_mix(salt, digits, len);
    for (i = 0u; i < 4u; i++)
    {
        if (verifier->bytes[4u + i] != (uint8_t)((h >> (8u * i)) & 0xFFu))
        {
            return 0;
        }
    }
    if ((verifier->bytes[8] != (uint8_t)((h >> 32) & 0xFFu)) ||
        (verifier->bytes[9] != (uint8_t)((h >> 40) & 0xFFu)) ||
        (verifier->bytes[10] != (uint8_t)((h >> 48) & 0xFFu)) ||
        (verifier->bytes[11] != (uint8_t)((h >> 56) & 0xFFu)))
    {
        return 0;
    }
    return 1;
}

/* ---------------- 测试替身：确定性随机源与内存保存 ---------------- */

typedef struct
{
    uint32_t seq;
    int fail;
    int same_remaining;
    uint8_t same_bytes[8];
    int calls;
} test_random_t;

static int test_fill(void *ctx, uint8_t *out, uint32_t len)
{
    test_random_t *rc = (test_random_t *)ctx;
    uint32_t i;

    if ((rc == NULL) || (out == NULL))
    {
        return 0;
    }
    rc->calls++;
    if (rc->fail != 0)
    {
        return 0;
    }
    if (rc->same_remaining > 0)
    {
        rc->same_remaining--;
        for (i = 0u; i < len; i++)
        {
            out[i] = (i < 8u) ? rc->same_bytes[i] : 0u;
        }
        return 1;
    }
    for (i = 0u; i < len; i++)
    {
        rc->seq++;
        out[i] = (uint8_t)((rc->seq * 37u + 0x5Au) & 0xFFu);
    }
    return 1;
}

static int snapshot_equal(const lock_pin_policy_snapshot_t *a,
                          const lock_pin_policy_snapshot_t *b)
{
    uint8_t i;
    uint8_t j;

    if ((a == NULL) || (b == NULL) || (a->peek_enabled != b->peek_enabled) ||
        (a->count != b->count))
    {
        return 0;
    }
    for (i = 0u; i < a->count; i++)
    {
        if (strcmp(a->items[i].ref, b->items[i].ref) != 0)
        {
            return 0;
        }
        if ((a->items[i].expire_sec != b->items[i].expire_sec) ||
            (a->items[i].max_uses != b->items[i].max_uses) ||
            (a->items[i].left != b->items[i].left) ||
            (a->items[i].pin_len != b->items[i].pin_len))
        {
            return 0;
        }
        for (j = 0u; j < LOCK_PIN_POLICY_VERIFIER_BYTES; j++)
        {
            if (a->items[i].verifier.bytes[j] != b->items[i].verifier.bytes[j])
            {
                return 0;
            }
        }
    }
    return 1;
}

/* ---------------- 通用辅助 ---------------- */

#define T0 1700000000u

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

    for (i = 0u; (i < len) && (i < (size_t)cap); i++)
    {
        if ((s[i] >= '0') && (s[i] <= '9'))
        {
            out[n] = (uint8_t)(s[i] - '0');
            n++;
        }
    }
    return n;
}

static int ref_format_ok(const char *ref)
{
    static const char hex[] = "0123456789abcdef";
    uint8_t i;
    uint8_t j;

    if ((ref == NULL) || (ref[0] != 't') || (strlen(ref) != LOCK_PIN_POLICY_REF_CHARS))
    {
        return 0;
    }
    for (i = 0u; i < 16u; i++)
    {
        int ok = 0;

        for (j = 0u; j < 16u; j++)
        {
            if (ref[1u + i] == hex[j])
            {
                ok = 1;
                break;
            }
        }
        if (ok == 0)
        {
            return 0;
        }
    }
    return 1;
}

typedef struct
{
    lock_pin_policy_t policy;
    lock_pin_verifier_if_t vif;
    lock_pin_random_if_t rif;
    test_verifier_t verifier;
    test_random_t random;
    lock_pin_verifier_t normal_verifier;
    uint8_t normal_len;
} pin_fixture_t;

static void fixture_init(pin_fixture_t *f, const char *normal_pin)
{
    uint8_t digits[LOCK_PIN_MAX_LEN];
    uint8_t n;

    memset(f, 0, sizeof(*f));
    f->verifier.salt = 0u;
    f->vif.ctx = &f->verifier;
    f->vif.generate = test_generate;
    f->vif.verify = test_verify;
    f->rif.ctx = &f->random;
    f->rif.fill = test_fill;
    f->random.seq = 0u;
    lock_pin_policy_init(&f->policy, 0);
    lock_pin_policy_bind_ifaces(&f->policy, &f->vif, &f->rif);
    n = digits_of(normal_pin, digits, (uint8_t)sizeof(digits));
    CHECK((n >= (uint8_t)LOCK_PIN_MIN_LEN) && (n <= (uint8_t)LOCK_PIN_MAX_LEN));
    f->normal_len = n;
    CHECK(test_generate(&f->verifier, digits, n, &f->normal_verifier) == 1);
}

static lock_pin_temp_status_t fixture_add(pin_fixture_t *f, const char *pin,
                                          uint32_t expire_sec, uint16_t max_uses,
                                          const lock_pin_clock_t *clock,
                                          lock_pin_temp_view_t *created)
{
    uint8_t digits[LOCK_PIN_MAX_LEN];
    uint8_t n = digits_of(pin, digits, (uint8_t)sizeof(digits));

    return lock_pin_policy_temp_add(&f->policy, digits, n, expire_sec, max_uses,
                                    clock, &f->normal_verifier, f->normal_len,
                                    created);
}

static lock_pin_auth_decision_t fixture_auth(pin_fixture_t *f, const char *pin,
                                             const lock_pin_clock_t *clock,
                                             const lock_auth_t *auth, uint32_t now_ms,
                                             lock_pin_auth_result_t *res)
{
    uint8_t digits[32];
    uint8_t n = digits_of(pin, digits, (uint8_t)sizeof(digits));

    return lock_pin_policy_authorize(&f->policy, digits, n,
                                     &f->normal_verifier, f->normal_len,
                                     clock, auth, now_ms, res);
}

static lock_pin_auth_decision_t fixture_auth_digits(pin_fixture_t *f,
                                                    const uint8_t *digits, uint8_t len,
                                                    const lock_pin_clock_t *clock,
                                                    const lock_auth_t *auth,
                                                    uint32_t now_ms,
                                                    lock_pin_auth_result_t *res)
{
    return lock_pin_policy_authorize(&f->policy, digits, len,
                                     &f->normal_verifier, f->normal_len,
                                     clock, auth, now_ms, res);
}

/* 01 集成最小流程：授权 pending 导出→保存→confirm→（可选）lock_auth 成功。 */
static int fixture_consume_finite(pin_fixture_t *f, const lock_pin_auth_result_t *pending,
                                  lock_auth_t *auth, uint32_t now_ms)
{
    lock_pin_policy_snapshot_t snap;

    if (lock_pin_policy_export(&f->policy, pending, &snap) != 1)
    {
        return 0;
    }
    if (lock_pin_policy_confirm_use(&f->policy, pending) != 1)
    {
        return 0;
    }
    if (auth != NULL)
    {
        return lock_auth_attempt(auth, LOCK_AUTH_METHOD_PIN, 1, now_ms);
    }
    return 1;
}

static void test_init_peek_default_and_persist(void)
{
    pin_fixture_t f;
    pin_fixture_t f2;
    lock_pin_policy_snapshot_t snap;
    lock_pin_policy_snapshot_t zero_snap;
    uint8_t i;

    fixture_init(&f, "000123");
    CHECK(lock_pin_policy_peek(&f.policy) == 0);
    CHECK(lock_pin_policy_count(&f.policy) == 0u);

    lock_pin_policy_set_peek(&f.policy, 1);
    CHECK(lock_pin_policy_peek(&f.policy) == 1);
    CHECK(lock_pin_policy_export(&f.policy, NULL, &snap) == 1);
    CHECK(snap.peek_enabled == 1u);
    CHECK(snap.count == 0u);

    fixture_init(&f2, "000123");
    CHECK(lock_pin_policy_peek(&f2.policy) == 0);
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 1); /* 已存设置优先 */
    CHECK(lock_pin_policy_peek(&f2.policy) == 1);

    memset(&zero_snap, 0, sizeof(zero_snap));
    zero_snap.peek_enabled = 0u;
    CHECK(lock_pin_policy_import(&f2.policy, &zero_snap) == 1);
    CHECK(lock_pin_policy_peek(&f2.policy) == 0);

    /* 非法 peek/参数：拒绝且不改动现有状态。 */
    CHECK(lock_pin_policy_export(&f.policy, NULL, NULL) == 0);
    CHECK(lock_pin_policy_import(&f2.policy, NULL) == 0);
    zero_snap.peek_enabled = 2u;
    CHECK(lock_pin_policy_import(&f2.policy, &zero_snap) == 0);
    CHECK(lock_pin_policy_peek(&f2.policy) == 0);
    CHECK(lock_pin_policy_import(NULL, &snap) == 0);
    CHECK(lock_pin_policy_export(NULL, NULL, &snap) == 0);
    CHECK(lock_pin_policy_peek(NULL) == 0);
    CHECK(lock_pin_policy_get_peek(NULL) == 0);
    CHECK(lock_pin_policy_set_peek(NULL, 1) == -1);
    lock_pin_policy_init(NULL, 0);
    lock_pin_policy_bind_ifaces(NULL, NULL, NULL);
    lock_pin_policy_temp_clear(NULL);
    CHECK(lock_pin_policy_count(NULL) == 0u);
    for (i = 0u; i < 4u; i++)
    {
        CHECK(lock_pin_policy_get(&f.policy, i, NULL) == 0);
    }
}

static void test_normal_pin_exact_and_input_guards(void)
{
    pin_fixture_t f;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_auth_result_t r;
    uint8_t d[32];
    uint8_t n;

    fixture_init(&f, "000123"); /* 前导零保留 */

    CHECK(fixture_auth(&f, "000123", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 0u);
    CHECK(fixture_auth(&f, "000124", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);

    n = digits_of("123", d, (uint8_t)sizeof(d));
    CHECK(fixture_auth_digits(&f, d, n, &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);

    CHECK(fixture_auth_digits(&f, NULL, 6u, &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_BAD_INPUT);
    CHECK(fixture_auth_digits(&f, d, 0u, &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_BAD_INPUT);

    digits_of("000123", d, (uint8_t)sizeof(d));
    d[5] = 10u; /* 非法数字值 */
    CHECK(fixture_auth_digits(&f, d, 6u, &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_BAD_INPUT);

    n = digits_of("00012345678901234", d, (uint8_t)sizeof(d)); /* 17 位 */
    CHECK(n == 17u);
    CHECK(fixture_auth_digits(&f, d, n, &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_BAD_INPUT);

    CHECK(lock_pin_policy_authorize(&f.policy, d, 6u, &f.normal_verifier,
                                    f.normal_len, &c, NULL, 1000u, NULL)
          == LOCK_PIN_AUTH_DENIED);
    CHECK(lock_pin_policy_authorize(NULL, d, 6u, &f.normal_verifier,
                                    f.normal_len, &c, NULL, 1000u, &r)
          == LOCK_PIN_AUTH_DENIED);

    /* normal_verifier 为 NULL：普通码不可用，且不保存明文。 */
    CHECK(lock_pin_policy_authorize(&f.policy, d, 6u, NULL, 0u, &c, NULL, 1000u, &r)
          == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);
    digits_of("000123", d, (uint8_t)sizeof(d));
    CHECK(lock_pin_policy_authorize(&f.policy, d, 6u, NULL, 0u, &c, NULL, 1000u, &r)
          == LOCK_PIN_AUTH_DENIED);

    /* 校验回调缺失：明确拒绝原因，不崩溃。 */
    {
        lock_pin_policy_t bare;
        lock_pin_clock_t c2 = clk(T0, 1);

        lock_pin_policy_init(&bare, 0);
        lock_pin_policy_bind_ifaces(&bare, NULL, NULL);
        CHECK(lock_pin_policy_authorize(&bare, d, 6u, &f.normal_verifier,
                                        f.normal_len, &c2, NULL, 1000u, &r)
              == LOCK_PIN_AUTH_DENIED);
        CHECK(r.deny_reason == LOCK_PIN_DENY_VERIFIER);
    }
}

static void test_auth_gate_lockout_and_unlock_window(void)
{
    pin_fixture_t f;
    lock_pin_clock_t c = clk(T0, 1);
    lock_auth_t auth;
    lock_pin_auth_result_t r;
    int i;
    uint32_t now = 1000u;
    int verify_before;

    fixture_init(&f, "000123");

    /* 解锁窗口内：不做密码匹配、不续期、不产生第二次失败。 */
    lock_auth_init(&auth, 1000u);
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 1, 1000u) == 1);
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_UNLOCKED);
    verify_before = f.verifier.verify_calls;
    CHECK(fixture_auth(&f, "000123", &c, &auth, 2000u, &r) == LOCK_PIN_AUTH_IGNORED_UNLOCKED);
    CHECK(fixture_auth(&f, "999999", &c, &auth, 2000u, &r) == LOCK_PIN_AUTH_IGNORED_UNLOCKED);
    CHECK(f.verifier.verify_calls == verify_before);
    CHECK(auth.fail_count == 0u);
    CHECK(auth.deadline_ms == 6000u);

    /* 达到 5 s 截止（state 仍为 UNLOCKED 但已过期）后允许重新匹配。 */
    CHECK(fixture_auth(&f, "000123", &c, &auth, 6000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(f.verifier.verify_calls > verify_before);

    /* 连续失败 5 次进入锁定；锁定期内先拒绝，不调用校验器。 */
    lock_auth_init(&auth, 0u);
    for (i = 0; i < 5; i++)
    {
        now += 100u;
        CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 0, now) == 0);
    }
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_LOCKOUT);
    verify_before = f.verifier.verify_calls;
    CHECK(fixture_auth(&f, "000123", &c, &auth, now + 1000u, &r)
          == LOCK_PIN_AUTH_IGNORED_LOCKED);
    CHECK(fixture_auth(&f, "000000", &c, &auth, now + 1000u, &r)
          == LOCK_PIN_AUTH_IGNORED_LOCKED);
    CHECK(f.verifier.verify_calls == verify_before);
    CHECK(lock_auth_fail_count(&auth) == 5u);

    /* 锁定到期后恢复匹配。 */
    CHECK(fixture_auth(&f, "000123", &c, &auth, auth.deadline_ms, &r)
          == LOCK_PIN_AUTH_NORMAL);
}

static void test_b1_one_time_and_restart(void)
{
    pin_fixture_t f;
    pin_fixture_t f2;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_policy_snapshot_t saved_after_use;
    lock_pin_policy_snapshot_t snap;
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t view;
    lock_pin_auth_result_t r;
    lock_pin_auth_result_t r2;
    lock_auth_t auth;

    fixture_init(&f, "000123");
    CHECK(fixture_add(&f, "654321", T0 + 3600u, 1u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(created.max_uses == 1u && created.left == 1u);
    CHECK(ref_format_ok(created.ref));

    CHECK(fixture_auth(&f, "654321", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u);
    CHECK(strcmp(r.ref, created.ref) == 0);

    /* 待扣阶段内存不变：保存前仍在。 */
    CHECK(lock_pin_policy_count(&f.policy) == 1u);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1);
    CHECK(view.left == 1u);

    /* 01→02 保存待扣快照：用完项在快照中移除。 */
    CHECK(lock_pin_policy_export(&f.policy, &r, &snap) == 1);
    CHECK(snap.count == 0u);
    saved_after_use = snap;
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r) == 1);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r) == 0); /* 不可重复扣次 */
    CHECK(lock_pin_policy_count(&f.policy) == 0u);

    /* 记录为 T：模拟 01 在 confirm 后调用 lock_auth 开锁，5 s 后回锁再复用拒绝。 */
    lock_auth_init(&auth, 1000u);
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 1, 1000u) == 1);
    CHECK(lock_auth_tick(&auth, 6000u) == 1);
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(fixture_auth(&f, "654321", &c, &auth, 6100u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 0, 6100u) == 0);
    CHECK(lock_auth_fail_count(&auth) == 1u);

    /* 重启：用 02 保存的快照恢复后同码仍拒绝。 */
    fixture_init(&f2, "000123");
    CHECK(lock_pin_policy_import(&f2.policy, &saved_after_use) == 1);
    CHECK(lock_pin_policy_count(&f2.policy) == 0u);
    CHECK(fixture_auth(&f2, "654321", &c, NULL, 7000u, &r2) == LOCK_PIN_AUTH_DENIED);

    /* 保存失败不得扣减/授权：用两次数码验证重试语义。 */
    CHECK(fixture_add(&f, "111222", T0 + 3600u, 2u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(fixture_auth(&f, "111222", &c, NULL, 8000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 2u && r.left_after == 1u);
    CHECK(lock_pin_policy_export(&f.policy, &r, &snap) == 1);
    CHECK(snap.count == 1u && snap.items[0].left == 1u);
    /* 模拟 02 保存失败：不 confirm、不调用 lock_auth；内存余量仍为 2。 */
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1);
    CHECK(view.left == 2u);
    CHECK(fixture_auth(&f, "111222", &c, NULL, 8100u, &r2) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r2.left_before == 2u && r2.left_after == 1u);
    CHECK(fixture_consume_finite(&f, &r2, NULL, 0u) == 1);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1);
    CHECK(view.left == 1u);
    CHECK(fixture_auth(&f, "111222", &c, NULL, 8200u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u);
    CHECK(lock_pin_policy_export(&f.policy, &r, &snap) == 1);
    CHECK(snap.count == 0u);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r) == 1);
    CHECK(lock_pin_policy_count(&f.policy) == 0u);
    CHECK(fixture_auth(&f, "111222", &c, NULL, 8300u, &r) == LOCK_PIN_AUTH_DENIED);
}

static void test_b2_time_boundaries_and_normal_still_works(void)
{
    pin_fixture_t f;
    lock_pin_clock_t good;
    lock_pin_clock_t bad;
    lock_pin_clock_t rollback;
    lock_pin_temp_view_t created;
    lock_pin_auth_result_t r;

    fixture_init(&f, "000123");
    good = clk(T0 + 50u, 1);
    bad = clk(T0 + 50u, 0);
    rollback = clk(T0 + 40u, 0);

    CHECK(fixture_add(&f, "222333", T0 + 100u, 0u, &good, &created) == LOCK_PIN_TEMP_OK);
    CHECK(created.max_uses == 0u && created.left == 0u);

    /* 截止秒前一秒：允许。 */
    good = clk(T0 + 99u, 1);
    CHECK(fixture_auth(&f, "222333", &good, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    /* 恰好截止秒：拒绝（严格小于）。 */
    good = clk(T0 + 100u, 1);
    CHECK(fixture_auth(&f, "222333", &good, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_EXPIRED);
    good = clk(T0 + 101u, 1);
    CHECK(fixture_auth(&f, "222333", &good, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);

    /* 未对时：临时码拒绝，普通码正常。 */
    CHECK(fixture_auth(&f, "222333", &bad, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_TIME_UNTRUSTED);
    CHECK(fixture_auth(&f, "000123", &bad, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);

    /* 时间回退（调用方将可信标志清 0）：临时码拒绝，普通码正常。 */
    CHECK(fixture_auth(&f, "222333", &rollback, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_TIME_UNTRUSTED);
    CHECK(fixture_auth(&f, "000123", &rollback, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);

    /* unixSec=0 即视为不可用时间。 */
    rollback = clk(0u, 1);
    CHECK(fixture_auth(&f, "222333", &rollback, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_TIME_UNTRUSTED);
    CHECK(fixture_auth(&f, "000123", &rollback, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);

    /* 有限次数码到期也拒绝（余量未动）。 */
    good = clk(T0 + 50u, 1);
    CHECK(fixture_add(&f, "222334", T0 + 100u, 2u, &good, &created) == LOCK_PIN_TEMP_OK);
    good = clk(T0 + 100u, 1);
    CHECK(fixture_auth(&f, "222334", &good, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_EXPIRED);
    CHECK(lock_pin_policy_get(&f.policy, 1u, &created) == 1);
    CHECK(created.left == 2u);

    /* ADD 在未对时/过期截止秒时拒绝。 */
    bad = clk(T0 + 50u, 0);
    CHECK(fixture_add(&f, "444555", T0 + 200u, 1u, &bad, &created) == LOCK_PIN_TEMP_ERR_TIME);
    good = clk(T0 + 100u, 1);
    CHECK(fixture_add(&f, "444555", T0 + 100u, 1u, &good, &created)
          == LOCK_PIN_TEMP_ERR_EXPIRED);
    CHECK(fixture_add(&f, "444555", T0 + 99u, 1u, &good, &created)
          == LOCK_PIN_TEMP_ERR_EXPIRED);
}

static void test_b3_limited_unlimited_del_capacity(void)
{
    pin_fixture_t f;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t v1;
    lock_pin_temp_view_t v2;
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t view;
    lock_pin_auth_result_t r;
    lock_pin_policy_snapshot_t snap;
    char finite_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    char unlimited_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    char other_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    uint8_t code[LOCK_PIN_LEN];
    uint8_t i;

    fixture_init(&f, "000123");
    CHECK(fixture_add(&f, "111222", T0 + 3600u, 2u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(finite_ref, created.ref);
    CHECK(created.left == 2u && created.max_uses == 2u);
    CHECK(fixture_add(&f, "333444", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(unlimited_ref, created.ref);
    CHECK(created.left == 0u && created.max_uses == 0u);
    CHECK(strcmp(finite_ref, unlimited_ref) != 0);
    CHECK(lock_pin_policy_count(&f.policy) == 2u);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &v1) == 1);
    CHECK(lock_pin_policy_get(&f.policy, 1u, &v2) == 1);
    CHECK(strcmp(v1.ref, finite_ref) == 0 && strcmp(v2.ref, unlimited_ref) == 0);

    /* 两次数码：第一次、第二次成功，第三次拒绝。 */
    CHECK(fixture_auth(&f, "111222", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 2u && r.left_after == 1u);
    CHECK(fixture_consume_finite(&f, &r, NULL, 0u) == 1);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1);
    CHECK(view.left == 1u);
    CHECK(fixture_auth(&f, "111222", &c, NULL, 1100u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u);
    CHECK(lock_pin_policy_export(&f.policy, &r, &snap) == 1);
    /* 有限项用完后快照只剩不限次项。 */
    CHECK(snap.count == 1u && strcmp(snap.items[0].ref, unlimited_ref) == 0);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r) == 1);
    CHECK(lock_pin_policy_count(&f.policy) == 1u);
    CHECK(fixture_auth(&f, "111222", &c, NULL, 1200u, &r) == LOCK_PIN_AUTH_DENIED);

    /* 不限次可重复使用。 */
    for (i = 0u; i < 3u; i++)
    {
        CHECK(fixture_auth(&f, "333444", &c, NULL, 1300u + i, &r)
              == LOCK_PIN_AUTH_TEMP_UNLIMITED);
        CHECK(r.left_before == 0u && r.left_after == 0u);
    }
    CHECK(lock_pin_policy_count(&f.policy) == 1u);

    /* 按 ref 删除立即失效；未知 ref 拒绝；非法 ref 参数错误。 */
    CHECK(lock_pin_policy_temp_del(&f.policy, unlimited_ref) == LOCK_PIN_TEMP_OK);
    CHECK(lock_pin_policy_count(&f.policy) == 0u);
    CHECK(fixture_auth(&f, "333444", &c, NULL, 1400u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(lock_pin_policy_temp_del(&f.policy, unlimited_ref) == LOCK_PIN_TEMP_ERR_NOT_FOUND);
    strcpy(other_ref, "t0000000000000000");
    CHECK(lock_pin_policy_temp_del(&f.policy, other_ref) == LOCK_PIN_TEMP_ERR_NOT_FOUND);
    CHECK(lock_pin_policy_temp_del(&f.policy, "T0000000000000000")
          == LOCK_PIN_TEMP_ERR_PARAM);
    CHECK(lock_pin_policy_temp_del(&f.policy, "t123") == LOCK_PIN_TEMP_ERR_PARAM);
    CHECK(lock_pin_policy_temp_del(&f.policy, NULL) == LOCK_PIN_TEMP_ERR_PARAM);
    CHECK(lock_pin_policy_temp_del(NULL, other_ref) == LOCK_PIN_TEMP_ERR_PARAM);

    /* 重复：普通码/有效临时码拒绝；删除后同码可再建；过期后可复用。 */
    CHECK(fixture_add(&f, "555666", T0 + 3600u, 1u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(finite_ref, created.ref);
    CHECK(fixture_add(&f, "555666", T0 + 3600u, 1u, &c, &created)
          == LOCK_PIN_TEMP_ERR_DUPLICATE_TEMP);
    CHECK(fixture_add(&f, "000123", T0 + 3600u, 1u, &c, &created)
          == LOCK_PIN_TEMP_ERR_DUPLICATE_NORMAL);
    CHECK(lock_pin_policy_temp_del(&f.policy, finite_ref) == LOCK_PIN_TEMP_OK);
    CHECK(fixture_add(&f, "555666", T0 + 3600u, 1u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(finite_ref, created.ref);
    CHECK(lock_pin_policy_temp_del(&f.policy, finite_ref) == LOCK_PIN_TEMP_OK);
    /* 过期项被 prune 后同码可复用。 */
    CHECK(fixture_add(&f, "666555", T0 + 100u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    c = clk(T0 + 100u, 1);
    CHECK(fixture_add(&f, "666555", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    c = clk(T0, 1);
    lock_pin_policy_temp_clear(&f.policy);
    CHECK(lock_pin_policy_count(&f.policy) == 0u);

    /* maxUses 范围：0..255 合法，256 参数错误。 */
    CHECK(fixture_add(&f, "123123", T0 + 3600u, 256u, &c, &created)
          == LOCK_PIN_TEMP_ERR_PARAM);
    CHECK(fixture_add(&f, "123123", T0 + 3600u, 255u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(created.left == 255u && created.max_uses == 255u);
    CHECK(lock_pin_policy_temp_del(&f.policy, created.ref) == LOCK_PIN_TEMP_OK);
    /* 必须提供普通码校验值以拒绝重号。 */
    digits_of("123321", code, (uint8_t)sizeof(code));
    CHECK(lock_pin_policy_temp_add(&f.policy, code, 6u, T0 + 3600u, 1u, &c,
                                   NULL, 0u, NULL) == LOCK_PIN_TEMP_ERR_VERIFIER);
    CHECK(lock_pin_policy_count(&f.policy) == 0u);

    /* 参数非法：长度、数字值。 */
    digits_of("123123", code, (uint8_t)sizeof(code));
    CHECK(lock_pin_policy_temp_add(&f.policy, code, 5u, T0 + 3600u, 1u, &c,
                                   &f.normal_verifier, f.normal_len, NULL)
          == LOCK_PIN_TEMP_ERR_PARAM);
    code[5] = 11u;
    CHECK(lock_pin_policy_temp_add(&f.policy, code, 6u, T0 + 3600u, 1u, &c,
                                   &f.normal_verifier, f.normal_len, NULL)
          == LOCK_PIN_TEMP_ERR_PARAM);

    /* 32 条有效项上限与 33 条 TEMP_FULL。 */
    lock_pin_policy_temp_clear(&f.policy);
    for (i = 0u; i < LOCK_PIN_POLICY_TEMP_MAX; i++)
    {
        code[0] = 0u;
        code[1] = 0u;
        code[2] = 0u;
        code[3] = 2u;
        code[4] = (uint8_t)((i / 10u) % 10u);
        code[5] = (uint8_t)(i % 10u);
        CHECK(lock_pin_policy_temp_add(&f.policy, code, 6u, T0 + 3600u, 0u, &c,
                                       &f.normal_verifier, f.normal_len, &created)
              == LOCK_PIN_TEMP_OK);
    }
    CHECK(lock_pin_policy_count(&f.policy) == LOCK_PIN_POLICY_TEMP_MAX);
    digits_of("009999", code, (uint8_t)sizeof(code));
    CHECK(lock_pin_policy_temp_add(&f.policy, code, 6u, T0 + 3600u, 1u, &c,
                                   &f.normal_verifier, f.normal_len, NULL)
          == LOCK_PIN_TEMP_ERR_FULL);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1);
    strcpy(finite_ref, view.ref);
    CHECK(lock_pin_policy_temp_del(&f.policy, finite_ref) == LOCK_PIN_TEMP_OK);
    CHECK(lock_pin_policy_temp_add(&f.policy, code, 6u, T0 + 3600u, 1u, &c,
                                   &f.normal_verifier, f.normal_len, NULL)
          == LOCK_PIN_TEMP_OK);
    CHECK(lock_pin_policy_count(&f.policy) == LOCK_PIN_POLICY_TEMP_MAX);
    lock_pin_policy_temp_clear(&f.policy);

    /* ref 冲突重试：前 3 次随机值相同，第 4 次得到唯一 ref。 */
    f.random.same_remaining = 3;
    for (i = 0u; i < 8u; i++)
    {
        f.random.same_bytes[i] = 0xAAu;
    }
    CHECK(fixture_add(&f, "121212", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(v1.ref, created.ref);
    CHECK(fixture_add(&f, "212121", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(v2.ref, created.ref);
    CHECK(strcmp(v1.ref, v2.ref) != 0);
    CHECK(ref_format_ok(v1.ref) && ref_format_ok(v2.ref));
    CHECK(lock_pin_policy_count(&f.policy) == 2u);

    /* 随机源失败与校验值生成失败：不占用槽位、不改计数。 */
    f.random.fail = 1;
    CHECK(fixture_add(&f, "343434", T0 + 3600u, 0u, &c, NULL) == LOCK_PIN_TEMP_ERR_RANDOM);
    CHECK(lock_pin_policy_count(&f.policy) == 2u);
    f.random.fail = 0;
    f.verifier.fail_generate = 1;
    CHECK(fixture_add(&f, "343434", T0 + 3600u, 0u, &c, NULL) == LOCK_PIN_TEMP_ERR_VERIFIER);
    CHECK(lock_pin_policy_count(&f.policy) == 2u);
    f.verifier.fail_generate = 0;
}

static void test_b4_peek(void)
{
    pin_fixture_t f;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_auth_result_t r;
    uint8_t digits[32];
    uint8_t n;
    int verify_before;

    fixture_init(&f, "012345"); /* 普通码含前导零 */
    CHECK(fixture_add(&f, "777888", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(lock_pin_policy_peek(&f.policy) == 0);

    /* 虚位关闭：只接受 6 位精确匹配；7..16 位拒绝。 */
    CHECK(fixture_auth(&f, "012345", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 0u);
    CHECK(fixture_auth(&f, "0123459", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_PEEK_DISABLED);
    CHECK(fixture_auth(&f, "90123450", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(fixture_auth(&f, "9012345", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(fixture_auth(&f, "777888", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(fixture_auth(&f, "07778880", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);

    /* 虚位开启：普通码首/中/尾与 16 位窗口命中；16 位上限。 */
    lock_pin_policy_set_peek(&f.policy, 1);
    CHECK(lock_pin_policy_peek(&f.policy) == 1);
    CHECK(fixture_auth(&f, "012345", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 0u);
    CHECK(fixture_auth(&f, "0123459", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    CHECK(fixture_auth(&f, "90123450", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    CHECK(fixture_auth(&f, "9012345", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    CHECK(fixture_auth(&f, "9999901234588888", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    CHECK(fixture_auth(&f, "9999999999012345", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);

    /* 17 位超长：整串拒绝，不截断、不调用校验器。 */
    n = digits_of("99999012345888887", digits, (uint8_t)sizeof(digits));
    CHECK(n == 17u);
    verify_before = f.verifier.verify_calls;
    CHECK(fixture_auth_digits(&f, digits, n, &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_BAD_INPUT);
    CHECK(f.verifier.verify_calls == verify_before);

    /* 非连续（子序列/乱序）不算命中。 */
    CHECK(fixture_auth(&f, "0123045", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);
    CHECK(fixture_auth(&f, "0011223344556677", &c, NULL, 1000u, &r)
          == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);

    /* 临时码不得使用虚位混串：夹杂临时码的 7/8 位仍拒绝；精确 6 位仍可用。 */
    CHECK(fixture_auth(&f, "777888", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(fixture_auth(&f, "7778880", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);
    CHECK(fixture_auth(&f, "07778880", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);
    CHECK(fixture_auth(&f, "17778888", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);
}

static void test_b4_key_input_16_and_single_failure(void)
{
    pin_fixture_t f;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_auth_result_t r;
    lock_auth_t auth;
    key_input_t ki;
    key_input_result_t kr;
    uint32_t now = 1000u;
    uint8_t typed[16];
    uint8_t taken[KEY_INPUT_BUF_MAX];
    uint8_t i;
    int n;
    int ev;

    fixture_init(&f, "012345");
    lock_pin_policy_set_peek(&f.policy, 1);

    /* 逐键输入：前 16 位为 "012345" + 10 个 9；第 17 位被 KI_EV_FULL 忽略并锁存溢出。 */
    key_input_init(&ki, now);
    for (i = 0u; i < 16u; i++)
    {
        uint8_t d = (i < 6u) ? (uint8_t)(i) : 9u;

        typed[i] = d;
        ev = (int)key_input_tick(&ki, (uint8_t)((uint8_t)KEYPAD_KEY_0 + d), now, &kr);
        now += 20u;
        CHECK(ev == (int)KI_EV_APPEND);
        (void)key_input_tick(&ki, (uint8_t)KEYPAD_KEY_NONE, now, &kr);
        now += 20u;
    }
    CHECK(key_input_len(&ki) == 16u);
    ev = (int)key_input_tick(&ki, (uint8_t)KEYPAD_KEY_9, now, &kr);
    now += 20u;
    CHECK(ev == (int)KI_EV_FULL);
    CHECK(key_input_len(&ki) == 16u);
    (void)key_input_tick(&ki, (uint8_t)KEYPAD_KEY_NONE, now, &kr);
    now += 20u;
    /* 溢出后提交：整次拒绝（SUBMIT len=0，提交槽为空），不得用截断的前 16 位认证。 */
    ev = (int)key_input_tick(&ki, (uint8_t)KEYPAD_KEY_HASH, now, &kr);
    now += 20u;
    CHECK(ev == (int)KI_EV_SUBMIT);
    CHECK(kr.len == 0u);
    CHECK(key_input_len(&ki) == 0u);
    n = key_input_take_submit(&ki, taken, (uint8_t)sizeof(taken));
    CHECK(n == 0);

    /* 溢出拒绝后重新逐键输入合法 16 位（不再按第 17 位），正常提交并按防窥窗口认证。 */
    for (i = 0u; i < 16u; i++)
    {
        uint8_t d = (i < 6u) ? (uint8_t)(i) : 9u;

        ev = (int)key_input_tick(&ki, (uint8_t)((uint8_t)KEYPAD_KEY_0 + d), now, &kr);
        now += 20u;
        CHECK(ev == (int)KI_EV_APPEND);
        (void)key_input_tick(&ki, (uint8_t)KEYPAD_KEY_NONE, now, &kr);
        now += 20u;
    }
    CHECK(key_input_len(&ki) == 16u);
    ev = (int)key_input_tick(&ki, (uint8_t)KEYPAD_KEY_HASH, now, &kr);
    now += 20u;
    CHECK(ev == (int)KI_EV_SUBMIT);
    CHECK(kr.len == 16u);
    n = key_input_take_submit(&ki, taken, (uint8_t)sizeof(taken));
    CHECK(n == 16);
    CHECK(memcmp(taken, typed, 16u) == 0);
    CHECK(lock_pin_policy_authorize(&f.policy, taken, 16u, &f.normal_verifier,
                                    f.normal_len, &c, NULL, now, &r)
          == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);

    /* 一次提交只产生一次 DENIED/一次 lock_auth 失败，不因滑动窗口多次计错。 */
    lock_auth_init(&auth, 1000u);
    now = 1000u;

    CHECK(fixture_auth(&f, "9988776655443322", &c, &auth, now, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(lock_auth_fail_count(&auth) == 0u); /* authorize 本身不改 lock_auth */
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 0, now) == 0);
    CHECK(lock_auth_fail_count(&auth) == 1u);

    now += 100u; /* DENIED 2 s 内继续累计 */
    CHECK(fixture_auth(&f, "0123045", &c, &auth, now, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 0, now) == 0);
    CHECK(lock_auth_fail_count(&auth) == 2u);

    now += 100u;
    /* 17 位超长整串也仅一次失败。 */
    {
        uint8_t seventeen[17];
        n = (int)digits_of("99999012345888887", seventeen, (uint8_t)sizeof(seventeen));
        CHECK(n == 17);
        CHECK(fixture_auth_digits(&f, seventeen, 17u, &c, &auth, now, &r)
              == LOCK_PIN_AUTH_DENIED);
        CHECK(r.deny_reason == LOCK_PIN_DENY_BAD_INPUT);
    }
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 0, now) == 0);
    CHECK(lock_auth_fail_count(&auth) == 3u);

    now += 100u;
    /* 虚位开启下错误混串仅一次失败。 */
    CHECK(fixture_auth(&f, "0123045", &c, &auth, now, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 0, now) == 0);
    CHECK(lock_auth_fail_count(&auth) == 4u);
}

static void test_persistence_export_import_and_invalid(void)
{
    pin_fixture_t f;
    pin_fixture_t f2;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_policy_snapshot_t snap;
    lock_pin_policy_snapshot_t before;
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t v;
    lock_pin_auth_result_t r;

    fixture_init(&f, "000123");
    lock_pin_policy_set_peek(&f.policy, 1);
    CHECK(fixture_add(&f, "102030", T0 + 600u, 2u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(fixture_add(&f, "040506", T0 + 1200u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);

    CHECK(lock_pin_policy_export(&f.policy, NULL, &snap) == 1);
    CHECK(snap.peek_enabled == 1u && snap.count == 2u);
    CHECK(snap.items[0].max_uses == 2u && snap.items[0].left == 2u);
    CHECK(snap.items[1].max_uses == 0u && snap.items[1].left == 0u);

    fixture_init(&f2, "000123");
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 1);
    CHECK(lock_pin_policy_peek(&f2.policy) == 1);
    CHECK(lock_pin_policy_count(&f2.policy) == 2u);
    CHECK(lock_pin_policy_get(&f2.policy, 0u, &v) == 1);
    CHECK(strcmp(v.ref, snap.items[0].ref) == 0 && v.left == 2u);
    CHECK(lock_pin_policy_get(&f2.policy, 1u, &v) == 1);
    CHECK(strcmp(v.ref, snap.items[1].ref) == 0 && v.max_uses == 0u && v.left == 0u);

    /* 恢复后旧码仍可验证。 */
    CHECK(fixture_auth(&f2, "102030", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(fixture_auth(&f2, "040506", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(fixture_auth(&f2, "000123", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);

    /* 导出/确认 pending 校验：篡改/陈旧结果拒绝。 */
    CHECK(fixture_auth(&f2, "102030", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(lock_pin_policy_export(&f2.policy, &r, &snap) == 1);
    CHECK(snap.items[0].left == 1u);
    r.left_after = 0u; /* 与 left_before=2 不一致 */
    CHECK(lock_pin_policy_export(&f2.policy, &r, &snap) == 0);
    CHECK(lock_pin_policy_confirm_use(&f2.policy, &r) == 0);
    r.left_after = 1u;
    r.ref[0] = 'x'; /* 非法 ref */
    CHECK(lock_pin_policy_export(&f2.policy, &r, &snap) == 0);
    CHECK(lock_pin_policy_confirm_use(&f2.policy, &r) == 0);
    r.ref[0] = 't';
    r.decision = LOCK_PIN_AUTH_NORMAL;
    CHECK(lock_pin_policy_export(&f2.policy, &r, &snap) == 0);
    CHECK(lock_pin_policy_confirm_use(&f2.policy, &r) == 0);
    r.decision = LOCK_PIN_AUTH_TEMP_FINITE;
    r.ref[16] = 'z'; /* 非十六进制 */
    CHECK(lock_pin_policy_export(&f2.policy, &r, &snap) == 0);
    r.ref[16] = '0'; /* 改回格式合法但不存在的 ref */
    CHECK(lock_pin_policy_export(&f2.policy, &r, &snap) == 0);
    CHECK(lock_pin_policy_confirm_use(&f2.policy, &r) == 0);

    /* 导入非法快照：拒绝且不改变已有状态。 */
    CHECK(lock_pin_policy_export(&f2.policy, NULL, &before) == 1);
    snap = before;
    snap.count = 33u;
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    snap.peek_enabled = 2u;
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    snap.items[1].ref[1] = 'G';
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    snap.items[1].ref[0] = 'x';
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    strcpy(snap.items[1].ref, snap.items[0].ref);
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    snap.items[0].left = 0u;
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    snap.items[0].left = 3u;
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    snap.items[1].left = 1u;
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    snap.items[0].expire_sec = 0u;
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 0);
    snap = before;
    CHECK(lock_pin_policy_export(&f2.policy, NULL, &snap) == 1);
    CHECK(snapshot_equal(&before, &snap) == 1);

    /* prune：截止秒前保留，到截止秒移除到期项，后项顺序不变。 */
    c = clk(T0 + 599u, 1);
    CHECK(lock_pin_policy_prune(&f2.policy, &c) == 0u);
    CHECK(lock_pin_policy_count(&f2.policy) == 2u);
    c = clk(T0 + 600u, 1);
    CHECK(lock_pin_policy_prune(&f2.policy, &c) == 1u);
    CHECK(lock_pin_policy_count(&f2.policy) == 1u);
    CHECK(lock_pin_policy_get(&f2.policy, 0u, &v) == 1);
    CHECK(v.max_uses == 0u && v.left == 0u);
    CHECK(lock_pin_policy_get(&f2.policy, 1u, &v) == 0);
    c = clk(T0 + 1200u, 1);
    CHECK(lock_pin_policy_prune(&f2.policy, &c) == 1u);
    CHECK(lock_pin_policy_count(&f2.policy) == 0u);
    CHECK(lock_pin_policy_prune(NULL, &c) == 0u);
}

/* ---------------- 真实文件存储替身（POSIX 文件 I/O，验证 03 快照持久化） ---------------- */

#define REAL_STORE_DIR        "firmware/build/native/"
#define REAL_STORE_FILE       REAL_STORE_DIR "lock_pin_policy_03_store.dat"
#define REAL_STORE_FILE_40    REAL_STORE_DIR "lock_pin_policy_03_store40.dat"
#define REAL_STORE_FILE_REM   REAL_STORE_DIR "lock_pin_policy_03_remain.dat"
#define REAL_STORE_MISSING    REAL_STORE_DIR "lock_pin_policy_03_no_such_dir/state.dat"

static void real_store_cleanup(const char *path)
{
    char tmp[256];

    (void)remove(path);
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) < (int)sizeof(tmp))
    {
        (void)remove(tmp);
    }
}

static int real_file_write(const char *path, const char *buf, uint32_t len,
                           int fail_rename)
{
    char tmp[256];
    FILE *fp;
    size_t wrote;
    int ok = 1;

    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
    {
        return 0;
    }
    fp = fopen(tmp, "wb");
    if (fp == NULL)
    {
        return 0;
    }
    wrote = fwrite(buf, 1u, (size_t)len, fp);
    if (wrote != (size_t)len)
    {
        ok = 0;
    }
    if (fflush(fp) != 0)
    {
        ok = 0;
    }
    if (fclose(fp) != 0)
    {
        ok = 0;
    }
    if (ok == 0)
    {
        (void)remove(tmp);
        return 0;
    }
    if (fail_rename != 0)
    {
        /* 临时文件已真实写入，但原子替换失败：必须保留旧目标文件、删除临时文件。 */
        (void)remove(tmp);
        return 0;
    }
#ifdef _WIN32
    /* Windows C 运行库的 rename 不覆盖已存在目标；测试替身先移除旧目标。 */
    (void)remove(path);
#endif
    if (rename(tmp, path) != 0)
    {
        (void)remove(tmp);
        return 0;
    }
    return 1;
}

static int real_file_read(const char *path, char *buf, uint32_t cap,
                          uint32_t *out_len)
{
    FILE *fp;
    size_t got;
    int read_err;
    int close_rc;

    if ((buf == NULL) || (cap < 2u))
    {
        return 0;
    }
    fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return 0;
    }
    got = fread(buf, 1u, (size_t)(cap - 1u), fp);
    read_err = ferror(fp);
    close_rc = fclose(fp);
    if ((read_err != 0) || (close_rc != 0))
    {
        return 0;
    }
    buf[got] = '\0';
    if (out_len != NULL)
    {
        *out_len = (uint32_t)got;
    }
    return 1;
}

static int real_policy_save(const char *path,
                            const lock_pin_policy_snapshot_t *snap,
                            int fail_rename)
{
    char encoded[LOCK_PIN_POLICY_SNAPSHOT_MAX_BYTES];
    uint32_t len = 0u;

    if (lock_pin_policy_snapshot_encode(snap, encoded,
                                        (uint32_t)sizeof(encoded), &len) == 0)
    {
        return 0;
    }
    return real_file_write(path, encoded, len, fail_rename);
}

static int real_policy_load(const char *path,
                            lock_pin_policy_snapshot_t *out)
{
    char encoded[LOCK_PIN_POLICY_SNAPSHOT_MAX_BYTES];
    uint32_t len = 0u;

    if (real_file_read(path, encoded, (uint32_t)sizeof(encoded), &len) == 0)
    {
        return 0;
    }
    return lock_pin_policy_snapshot_decode(out, encoded, len);
}

/* 校验器调用次数：精确 6 位临时码循环内不得重复校验普通码；一次提交最多一轮。 */
static void test_verifier_call_counts(void)
{
    pin_fixture_t f;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_auth_result_t r;

    fixture_init(&f, "000123");
    CHECK(fixture_add(&f, "111222", T0 + 3600u, 1u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(fixture_add(&f, "333444", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(fixture_add(&f, "555666", T0 + 3600u, 2u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(lock_pin_policy_count(&f.policy) == 3u);

    f.verifier.verify_calls = 0;
    CHECK(fixture_auth(&f, "000123", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(f.verifier.verify_calls == 1);

    f.verifier.verify_calls = 0;
    CHECK(fixture_auth(&f, "555666", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 2u && r.left_after == 1u);
    CHECK(f.verifier.verify_calls == 4); /* 普通码 1 次 + 3 条临时码各 1 次，无循环内重复普通码校验 */

    f.verifier.verify_calls = 0;
    CHECK(fixture_auth(&f, "111222", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(f.verifier.verify_calls == 2); /* 普通码 1 次 + 第 1 条临时码命中 */

    f.verifier.verify_calls = 0;
    CHECK(fixture_auth(&f, "333444", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(f.verifier.verify_calls == 3); /* 普通码 1 次 + 第 1 条未中 + 第 2 条命中 */

    f.verifier.verify_calls = 0;
    CHECK(fixture_auth(&f, "999999", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);
    CHECK(f.verifier.verify_calls == 4); /* 普通码 1 次 + 3 条临时码，每项各 1 次 */

    /* 虚位 7..16 位：只按窗口校验普通码，不校验任何临时码。 */
    lock_pin_policy_set_peek(&f.policy, 1);
    f.verifier.verify_calls = 0;
    CHECK(fixture_auth(&f, "0000123", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    CHECK(f.verifier.verify_calls == 2); /* 7 位输入有 2 个 6 位窗口 */

    f.verifier.verify_calls = 0;
    CHECK(fixture_auth(&f, "9999999999000123", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    CHECK(f.verifier.verify_calls == 11); /* 16 位输入 11 个窗口，无临时码校验 */

    /* 新增时重复校验也只调用必要次数。 */
    f.verifier.verify_calls = 0;
    CHECK(fixture_add(&f, "111222", T0 + 3600u, 1u, &c, &created)
          == LOCK_PIN_TEMP_ERR_DUPLICATE_TEMP);
    CHECK(f.verifier.verify_calls == 2); /* 普通码 1 次 + 第 1 条临时码命中 */

    f.verifier.verify_calls = 0;
    CHECK(fixture_add(&f, "000123", T0 + 3600u, 1u, &c, &created)
          == LOCK_PIN_TEMP_ERR_DUPLICATE_NORMAL);
    CHECK(f.verifier.verify_calls == 1);
}

/* 耗尽项删除与不限次 left=0 的语义区分（禁止混淆）。 */
static void test_exhausted_vs_unlimited_semantics(void)
{
    pin_fixture_t f;
    pin_fixture_t f2;
    pin_fixture_t f3;
    pin_fixture_t f4;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t view;
    lock_pin_auth_result_t r;
    lock_pin_policy_snapshot_t snap;
    lock_pin_policy_snapshot_t after;
    lock_pin_policy_snapshot_t bad;
    char finite_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    char unlimited_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];

    fixture_init(&f, "000123");
    CHECK(fixture_add(&f, "111222", T0 + 3600u, 1u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(finite_ref, created.ref);
    CHECK(fixture_add(&f, "333444", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(unlimited_ref, created.ref);

    CHECK(lock_pin_policy_export(&f.policy, NULL, &snap) == 1);
    CHECK(lock_pin_policy_snapshot_validate(&snap) == 1);
    CHECK(snap.count == 2u);
    CHECK(snap.items[0].max_uses == 1u && snap.items[0].left == 1u);
    CHECK(snap.items[1].max_uses == 0u && snap.items[1].left == 0u);

    fixture_init(&f2, "000123");
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 1);
    CHECK(lock_pin_policy_count(&f2.policy) == 2u);

    /* 有限次一次用完：待扣 snapshot 移除耗尽项，仅保留不限次项。 */
    CHECK(fixture_auth(&f2, "111222", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u);
    CHECK(lock_pin_policy_export(&f2.policy, &r, &after) == 1);
    CHECK(after.count == 1u);
    CHECK(strcmp(after.items[0].ref, unlimited_ref) == 0);
    CHECK(after.items[0].max_uses == 0u && after.items[0].left == 0u);
    CHECK(lock_pin_policy_snapshot_validate(&after) == 1);
    /* pending 尚未 confirm：内存仍有两项，有限项 left 仍为 1。 */
    CHECK(lock_pin_policy_count(&f2.policy) == 2u);
    CHECK(lock_pin_policy_get(&f2.policy, 0u, &view) == 1 && view.left == 1u);
    CHECK(lock_pin_policy_get(&f2.policy, 1u, &view) == 1);
    CHECK(view.max_uses == 0u && view.left == 0u);

    CHECK(lock_pin_policy_confirm_use(&f2.policy, &r) == 1);
    CHECK(lock_pin_policy_count(&f2.policy) == 1u);
    CHECK(lock_pin_policy_get(&f2.policy, 0u, &view) == 1);
    CHECK(strcmp(view.ref, unlimited_ref) == 0);
    CHECK(view.max_uses == 0u && view.left == 0u); /* 有效不限次，不是耗尽 */
    CHECK(lock_pin_policy_prune(&f2.policy, &c) == 0u);
    CHECK(lock_pin_policy_count(&f2.policy) == 1u);
    CHECK(fixture_auth(&f2, "333444", &c, NULL, 1200u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(fixture_auth(&f2, "111222", &c, NULL, 1200u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);
    CHECK(lock_pin_policy_export(&f2.policy, NULL, &after) == 1);
    CHECK(after.count == 1u && after.items[0].max_uses == 0u && after.items[0].left == 0u);

    /* 不限次项经导出/编码/解码/导入/重启仍保留且可重复使用。 */
    fixture_init(&f3, "000123");
    CHECK(lock_pin_policy_import(&f3.policy, &after) == 1);
    CHECK(lock_pin_policy_count(&f3.policy) == 1u);
    CHECK(fixture_auth(&f3, "333444", &c, NULL, 1300u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(fixture_auth(&f3, "333444", &c, NULL, 1400u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);

    /* 非法快照必须拒绝：有限项 left==0（耗尽快照）、left>max、不限项 left!=0、expire=0、重复 ref、count>32、peek>1。 */
    bad = snap;
    bad.items[0].left = 0u;
    CHECK(lock_pin_policy_snapshot_validate(&bad) == 0);
    CHECK(lock_pin_policy_import(&f3.policy, &bad) == 0);
    CHECK(lock_pin_policy_count(&f3.policy) == 1u); /* 失败不改动原状态 */
    bad = snap;
    bad.items[0].left = 2u;
    CHECK(lock_pin_policy_snapshot_validate(&bad) == 0);
    bad = snap;
    bad.items[1].left = 1u;
    CHECK(lock_pin_policy_snapshot_validate(&bad) == 0);
    CHECK(lock_pin_policy_import(&f3.policy, &bad) == 0);
    bad = snap;
    bad.items[0].expire_sec = 0u;
    CHECK(lock_pin_policy_snapshot_validate(&bad) == 0);
    bad = snap;
    strcpy(bad.items[1].ref, bad.items[0].ref);
    CHECK(lock_pin_policy_snapshot_validate(&bad) == 0);
    bad = snap;
    bad.count = 33u;
    CHECK(lock_pin_policy_snapshot_validate(&bad) == 0);
    bad = snap;
    bad.peek_enabled = 2u;
    CHECK(lock_pin_policy_snapshot_validate(&bad) == 0);

    /* 若历史/异常状态把有限项留到 left==0：prune 删除它，但保留不限次 left==0 项；confirm 不接受不限项。 */
    fixture_init(&f4, "000123");
    CHECK(lock_pin_policy_import(&f4.policy, &snap) == 1);
    f4.policy.items[0].left = 0u;
    CHECK(lock_pin_policy_prune(&f4.policy, &c) == 1u);
    CHECK(lock_pin_policy_count(&f4.policy) == 1u);
    CHECK(lock_pin_policy_get(&f4.policy, 0u, &view) == 1);
    CHECK(strcmp(view.ref, unlimited_ref) == 0 && view.max_uses == 0u && view.left == 0u);
    CHECK(lock_pin_policy_export(&f4.policy, NULL, &after) == 1);
    CHECK(lock_pin_policy_snapshot_validate(&after) == 1);
    memset(&r, 0, sizeof(r));
    r.decision = LOCK_PIN_AUTH_TEMP_FINITE;
    strcpy(r.ref, unlimited_ref);
    r.left_before = 1u;
    r.left_after = 0u;
    CHECK(lock_pin_policy_confirm_use(&f4.policy, &r) == 0);
    CHECK(lock_pin_policy_count(&f4.policy) == 1u);
    strcpy(r.ref, finite_ref);
    CHECK(lock_pin_policy_confirm_use(&f4.policy, &r) == 0);
}

/* 快照编解码边界。 */
static void test_snapshot_codec_edges(void)
{
    pin_fixture_t f;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_policy_snapshot_t snap;
    lock_pin_policy_snapshot_t snap_unlim;
    lock_pin_policy_snapshot_t out;
    lock_pin_policy_snapshot_t bad;
    char enc[LOCK_PIN_POLICY_SNAPSHOT_MAX_BYTES];
    char enc2[LOCK_PIN_POLICY_SNAPSHOT_MAX_BYTES];
    char small[32];
    char *p;
    uint32_t len = 0u;
    uint32_t len2;

    fixture_init(&f, "000123");
    CHECK(fixture_add(&f, "424242", T0 + 3600u, 2u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(lock_pin_policy_export(&f.policy, NULL, &snap) == 1);
    CHECK(lock_pin_policy_snapshot_encode(NULL, enc, (uint32_t)sizeof(enc), &len) == 0);
    CHECK(lock_pin_policy_snapshot_encode(&snap, NULL, (uint32_t)sizeof(enc), &len) == 0);
    CHECK(lock_pin_policy_snapshot_encode(&snap, enc, 0u, &len) == 0);
    CHECK(lock_pin_policy_snapshot_encode(&snap, small, (uint32_t)sizeof(small), &len) == 0);
    CHECK(lock_pin_policy_snapshot_encode(&snap, enc, (uint32_t)sizeof(enc), NULL) == 1);

    CHECK(lock_pin_policy_snapshot_encode(&snap, enc, (uint32_t)sizeof(enc), &len) == 1);
    CHECK(len > 0u);
    CHECK(lock_pin_policy_snapshot_decode(&out, enc, len) == 1);
    CHECK(snapshot_equal(&snap, &out) == 1);

    CHECK(lock_pin_policy_snapshot_decode(NULL, enc, len) == 0);
    CHECK(lock_pin_policy_snapshot_decode(&out, NULL, len) == 0);
    CHECK(lock_pin_policy_snapshot_decode(&out, enc, 0u) == 0);

    /* 失败不得改动 *out。 */
    memset(&out, 0x5Au, sizeof(out));
    CHECK(lock_pin_policy_snapshot_decode(&out, enc, len - 3u) == 0);
    CHECK(out.peek_enabled == 0x5Au);

    /* 版本/行数错误。 */
    memcpy(enc2, enc, (size_t)len + 1u);
    enc2[2] = '3'; /* LP3 未知版本 */
    CHECK(lock_pin_policy_snapshot_decode(&out, enc2, len) == 0);
    memcpy(enc2, enc, (size_t)len + 1u);
    p = strstr(enc2, "N 1\n");
    CHECK(p != NULL);
    if (p != NULL)
    {
        p[2] = '2'; /* count=2 但只有一个 R 行 */
    }
    CHECK(lock_pin_policy_snapshot_decode(&out, enc2, len) == 0);
    CHECK(len + 6u <= (uint32_t)sizeof(enc2));
    memcpy(enc2, enc, (size_t)len);
    memcpy(enc2 + len, "JUNK\n", 6u);
    CHECK(lock_pin_policy_snapshot_decode(&out, enc2, len + 5u) == 0);

    /* 非法 hex：末尾 hex 字符改成非十六进制。 */
    memcpy(enc2, enc, (size_t)len + 1u);
    p = strrchr(enc2, '\n');
    CHECK((p != NULL) && (p > enc2));
    if ((p != NULL) && (p > enc2))
    {
        p[-1] = 'g';
    }
    CHECK(lock_pin_policy_snapshot_decode(&out, enc2, len) == 0);

    /* 有限项 left=0 / left>max 文本必须拒绝。 */
    memcpy(enc2, enc, (size_t)len + 1u);
    p = strstr(enc2, " 2 2 ");
    CHECK(p != NULL);
    if (p != NULL)
    {
        p[3] = '0';
    }
    CHECK(lock_pin_policy_snapshot_decode(&out, enc2, len) == 0);
    memcpy(enc2, enc, (size_t)len + 1u);
    if (p != NULL)
    {
        p = strstr(enc2, " 2 2 ");
    }
    CHECK(p != NULL);
    if (p != NULL)
    {
        p[3] = '3';
    }
    CHECK(lock_pin_policy_snapshot_decode(&out, enc2, len) == 0);

    /* 不限次 max=0 left=0 可解码；left!=0 拒绝。 */
    CHECK(fixture_add(&f, "525252", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    CHECK(lock_pin_policy_export(&f.policy, NULL, &snap_unlim) == 1);
    CHECK(lock_pin_policy_snapshot_encode(&snap_unlim, enc, (uint32_t)sizeof(enc), &len2) == 1);
    CHECK(lock_pin_policy_snapshot_decode(&out, enc, len2) == 1);
    CHECK(snapshot_equal(&snap_unlim, &out) == 1);
    memcpy(enc2, enc, (size_t)len2 + 1u);
    p = strstr(enc2, " 0 0 ");
    CHECK(p != NULL);
    if (p != NULL)
    {
        p[3] = '1';
    }
    CHECK(lock_pin_policy_snapshot_decode(&out, enc2, len2) == 0);

    /* 编码也拒绝非法/重复快照。 */
    bad = snap_unlim;
    strcpy(bad.items[1].ref, bad.items[0].ref);
    CHECK(lock_pin_policy_snapshot_validate(&bad) == 0);
    CHECK(lock_pin_policy_snapshot_encode(&bad, enc, (uint32_t)sizeof(enc), &len) == 0);
    bad = snap;
    bad.items[0].left = 0u;
    CHECK(lock_pin_policy_snapshot_encode(&bad, enc, (uint32_t)sizeof(enc), &len) == 0);
}

/* 有限次“保存成功→confirm→授权”顺序与真实文件保存失败路径。 */
static void test_real_file_finite_order_and_save_failure(void)
{
    pin_fixture_t f;
    pin_fixture_t f2;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t view;
    lock_pin_auth_result_t r;
    lock_pin_auth_result_t r2;
    lock_pin_policy_snapshot_t snap;
    lock_pin_policy_snapshot_t snap_after;
    lock_pin_policy_snapshot_t loaded;
    lock_auth_t auth;
    char filebuf[LOCK_PIN_POLICY_SNAPSHOT_MAX_BYTES];
    char oldbuf[LOCK_PIN_POLICY_SNAPSHOT_MAX_BYTES];
    char finite_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    uint32_t filelen = 0u;
    uint32_t oldlen = 0u;

    real_store_cleanup(REAL_STORE_FILE);
    real_store_cleanup(REAL_STORE_MISSING);
    fixture_init(&f, "000123");
    lock_pin_policy_set_peek(&f.policy, 1);
    CHECK(fixture_add(&f, "123321", T0 + 3600u, 2u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(finite_ref, created.ref);
    CHECK(lock_pin_policy_export(&f.policy, NULL, &snap) == 1);
    CHECK(real_policy_save(REAL_STORE_FILE, &snap, 0) == 1);

    /* 真实文件存在且包含完整字段/防窥设置，不含明文密码。 */
    CHECK(real_file_read(REAL_STORE_FILE, filebuf, (uint32_t)sizeof(filebuf), &filelen) == 1);
    CHECK(filelen > 0u);
    CHECK(strncmp(filebuf, "LP2\n", 4u) == 0);
    CHECK(strstr(filebuf, "K 1\n") != NULL);
    CHECK(strstr(filebuf, finite_ref) != NULL);
    CHECK(strstr(filebuf, " 2 2 6 ") != NULL);
    CHECK(strstr(filebuf, "1700003600") != NULL);
    CHECK(strstr(filebuf, "123321") == NULL);
    CHECK(strstr(filebuf, "000123") == NULL);
    memcpy(oldbuf, filebuf, (size_t)filelen + 1u);
    oldlen = filelen;

    /* 重启后从真实文件恢复完整策略与防窥设置。 */
    fixture_init(&f2, "000123");
    CHECK(real_policy_load(REAL_STORE_FILE, &loaded) == 1);
    CHECK(lock_pin_policy_import(&f2.policy, &loaded) == 1);
    CHECK(lock_pin_policy_peek(&f2.policy) == 1);
    CHECK(lock_pin_policy_count(&f2.policy) == 1u);
    CHECK(lock_pin_policy_get(&f2.policy, 0u, &view) == 1);
    CHECK(strcmp(view.ref, finite_ref) == 0 && view.left == 2u && view.max_uses == 2u);

    /* 授权返回待扣结果，此时内存未变化、不能开锁。 */
    lock_auth_init(&auth, 1000u);
    CHECK(fixture_auth(&f, "123321", &c, &auth, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 2u && r.left_after == 1u);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1 && view.left == 2u);
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(lock_pin_policy_export(&f.policy, &r, &snap_after) == 1);
    CHECK(snap_after.count == 1u && snap_after.items[0].left == 1u);

    /* 保存失败 1：真实临时文件已写但 rename 失败，旧快照保持原值。 */
    CHECK(real_policy_save(REAL_STORE_FILE, &snap_after, 1) == 0);
    CHECK(real_file_read(REAL_STORE_FILE, filebuf, (uint32_t)sizeof(filebuf), &filelen) == 1);
    CHECK(filelen == oldlen);
    CHECK(memcmp(filebuf, oldbuf, (size_t)oldlen) == 0);
    CHECK(real_policy_load(REAL_STORE_FILE, &loaded) == 1);
    CHECK(loaded.items[0].left == 2u);
    /* 保存失败：不 confirm、不开锁，内存仍 2，lock_auth 维持待机；重试仍从 2 扣。 */
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1 && view.left == 2u);
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_IDLE);
    CHECK(lock_auth_fail_count(&auth) == 0u);
    CHECK(fixture_auth(&f, "123321", &c, &auth, 1000u, &r2) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r2.left_before == 2u && r2.left_after == 1u);

    /* 保存失败 2：父目录不存在，真实 fopen 失败。 */
    CHECK(real_policy_save(REAL_STORE_MISSING, &snap_after, 0) == 0);
    CHECK(real_file_read(REAL_STORE_MISSING, filebuf, (uint32_t)sizeof(filebuf), &filelen) == 0);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1 && view.left == 2u);
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_IDLE);

    /* 保存成功后才 confirm 落地内存，再调 lock_auth_attempt 授权。 */
    CHECK(real_policy_save(REAL_STORE_FILE, &snap_after, 0) == 1);
    CHECK(real_policy_load(REAL_STORE_FILE, &loaded) == 1);
    CHECK(loaded.count == 1u && loaded.items[0].left == 1u);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r2) == 1);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1 && view.left == 1u);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r2) == 0); /* 不可重复扣次 */
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1 && view.left == 1u);
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 1, 1000u) == 1);
    CHECK(lock_auth_state(&auth) == LOCK_AUTH_STATE_UNLOCKED);

    /* 最后一次：待扣 snapshot 移除耗尽项，保存成功→confirm→授权，重启不复活。 */
    CHECK(fixture_auth(&f, "123321", &c, NULL, 2000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u);
    CHECK(lock_pin_policy_export(&f.policy, &r, &snap_after) == 1);
    CHECK(snap_after.count == 0u);
    CHECK(real_policy_save(REAL_STORE_FILE, &snap_after, 0) == 1);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r) == 1);
    CHECK(lock_pin_policy_count(&f.policy) == 0u);
    lock_auth_init(&auth, 2000u);
    CHECK(lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 1, 2000u) == 1);

    fixture_init(&f2, "000123");
    CHECK(real_policy_load(REAL_STORE_FILE, &loaded) == 1);
    CHECK(lock_pin_policy_import(&f2.policy, &loaded) == 1);
    CHECK(lock_pin_policy_peek(&f2.policy) == 1);
    CHECK(lock_pin_policy_count(&f2.policy) == 0u);
    CHECK(fixture_auth(&f2, "123321", &c, NULL, 3000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(lock_pin_policy_temp_del(&f.policy, finite_ref) == LOCK_PIN_TEMP_ERR_NOT_FOUND);

    real_store_cleanup(REAL_STORE_FILE);
    real_store_cleanup(REAL_STORE_MISSING);
}

/* 连续 40 次一次码发放+核销（真实文件落盘/多处重启），32 上限与防窥恢复。 */
static void test_real_file_40_one_time_and_restart(void)
{
    pin_fixture_t f;
    pin_fixture_t fr;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t view;
    lock_pin_auth_result_t r;
    lock_pin_policy_snapshot_t snap;
    lock_pin_policy_snapshot_t loaded;
    lock_auth_t auth;
    char pin[8];
    char prev_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    int i;
    int all_ok = 1;

    real_store_cleanup(REAL_STORE_FILE_40);
    fixture_init(&f, "000123");
    lock_pin_policy_set_peek(&f.policy, 1);
    prev_ref[0] = '\0';

    for (i = 0; i < 40; i++)
    {
        (void)snprintf(pin, sizeof(pin), "%06d", 700000 + i);
        if (fixture_add(&f, pin, T0 + 3600u, 1u, &c, &created) != LOCK_PIN_TEMP_OK)
        {
            all_ok = 0;
            break;
        }
        if (lock_pin_policy_count(&f.policy) != 1u)
        {
            all_ok = 0;
            break;
        }
        if ((prev_ref[0] != '\0') && (strcmp(created.ref, prev_ref) == 0))
        {
            all_ok = 0;
            break;
        }
        strcpy(prev_ref, created.ref);
        if (fixture_auth(&f, pin, &c, NULL, 1000u + (uint32_t)i * 100u, &r)
            != LOCK_PIN_AUTH_TEMP_FINITE)
        {
            all_ok = 0;
            break;
        }
        if ((r.left_before != 1u) || (r.left_after != 0u))
        {
            all_ok = 0;
            break;
        }
        if (lock_pin_policy_count(&f.policy) != 1u)
        {
            all_ok = 0;
            break;
        }
        if (lock_pin_policy_export(&f.policy, &r, &snap) != 1)
        {
            all_ok = 0;
            break;
        }
        if ((snap.count != 0u) || (lock_pin_policy_snapshot_validate(&snap) != 1))
        {
            all_ok = 0;
            break;
        }
        if (real_policy_save(REAL_STORE_FILE_40, &snap, 0) != 1)
        {
            all_ok = 0;
            break;
        }
        if (lock_pin_policy_confirm_use(&f.policy, &r) != 1)
        {
            all_ok = 0;
            break;
        }
        if (lock_pin_policy_count(&f.policy) != 0u)
        {
            all_ok = 0;
            break;
        }
        lock_auth_init(&auth, 5000u + (uint32_t)i * 100u);
        if (lock_auth_attempt(&auth, LOCK_AUTH_METHOD_PIN, 1,
                              5000u + (uint32_t)i * 100u) != 1)
        {
            all_ok = 0;
            break;
        }
        if (((i % 10) == 9) || (i == 0))
        {
            fixture_init(&fr, "000123");
            if (real_policy_load(REAL_STORE_FILE_40, &loaded) != 1)
            {
                all_ok = 0;
                break;
            }
            if (lock_pin_policy_import(&fr.policy, &loaded) != 1)
            {
                all_ok = 0;
                break;
            }
            if ((lock_pin_policy_peek(&fr.policy) != 1) ||
                (lock_pin_policy_count(&fr.policy) != 0u))
            {
                all_ok = 0;
                break;
            }
            if (fixture_auth(&fr, pin, &c, NULL, 6000u, &r) != LOCK_PIN_AUTH_DENIED)
            {
                all_ok = 0;
                break;
            }
        }
    }
    CHECK(all_ok == 1);

    /* 32 条有效项完整落盘并恢复，第 33 条 FULL。 */
    for (i = 0; i < 32; i++)
    {
        (void)snprintf(pin, sizeof(pin), "%06d", 810000 + i);
        CHECK(fixture_add(&f, pin, T0 + 3600u + (uint32_t)i, (uint16_t)(i % 3),
                          &c, &created) == LOCK_PIN_TEMP_OK);
    }
    CHECK(lock_pin_policy_count(&f.policy) == 32u);
    CHECK(lock_pin_policy_export(&f.policy, NULL, &snap) == 1);
    CHECK(snap.count == 32u && snap.peek_enabled == 1u);
    CHECK(real_policy_save(REAL_STORE_FILE_40, &snap, 0) == 1);
    fixture_init(&fr, "000123");
    CHECK(real_policy_load(REAL_STORE_FILE_40, &loaded) == 1);
    CHECK(lock_pin_policy_import(&fr.policy, &loaded) == 1);
    CHECK(lock_pin_policy_peek(&fr.policy) == 1);
    CHECK(lock_pin_policy_count(&fr.policy) == 32u);
    CHECK(lock_pin_policy_get(&fr.policy, 0u, &view) == 1);
    CHECK(view.max_uses == 0u && view.left == 0u && view.expire_sec == T0 + 3600u);
    CHECK(lock_pin_policy_get(&fr.policy, 31u, &view) == 1);
    CHECK(view.max_uses == 1u && view.left == 1u && view.expire_sec == T0 + 3631u);
    CHECK(fixture_add(&fr, "819999", T0 + 3600u, 1u, &c, &created)
          == LOCK_PIN_TEMP_ERR_FULL);
    CHECK(fixture_auth(&fr, "810000", &c, NULL, 7000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(fixture_auth(&fr, "810001", &c, NULL, 7000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u);

    real_store_cleanup(REAL_STORE_FILE_40);
}

/* 剩余次数与防窥设置经真实文件重启恢复；耗尽后不复活、不限项仍可用。 */
static void test_real_file_remaining_uses_and_peek_restore(void)
{
    pin_fixture_t f;
    pin_fixture_t f2;
    lock_pin_clock_t c = clk(T0, 1);
    lock_pin_temp_view_t created;
    lock_pin_temp_view_t view;
    lock_pin_auth_result_t r;
    lock_pin_policy_snapshot_t snap;
    char finite_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    char unlimited_ref[LOCK_PIN_POLICY_REF_CHARS + 1u];

    real_store_cleanup(REAL_STORE_FILE_REM);
    fixture_init(&f, "000123");
    lock_pin_policy_set_peek(&f.policy, 1);
    CHECK(fixture_add(&f, "246810", T0 + 3600u, 3u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(finite_ref, created.ref);
    CHECK(fixture_add(&f, "135790", T0 + 3600u, 0u, &c, &created) == LOCK_PIN_TEMP_OK);
    strcpy(unlimited_ref, created.ref);
    CHECK(lock_pin_policy_export(&f.policy, NULL, &snap) == 1);
    CHECK(real_policy_save(REAL_STORE_FILE_REM, &snap, 0) == 1);

    CHECK(fixture_auth(&f, "246810", &c, NULL, 1000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 3u && r.left_after == 2u);
    CHECK(lock_pin_policy_export(&f.policy, &r, &snap) == 1);
    CHECK(snap.count == 2u && snap.items[0].left == 2u);
    CHECK(real_policy_save(REAL_STORE_FILE_REM, &snap, 0) == 1);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r) == 1);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1 && view.left == 2u);

    /* 重启：剩余 2 次、防窥开启、不限项仍在。 */
    fixture_init(&f2, "000123");
    CHECK(lock_pin_policy_peek(&f2.policy) == 0);
    CHECK(real_policy_load(REAL_STORE_FILE_REM, &snap) == 1);
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 1);
    CHECK(lock_pin_policy_peek(&f2.policy) == 1);
    CHECK(lock_pin_policy_count(&f2.policy) == 2u);
    CHECK(lock_pin_policy_get(&f2.policy, 0u, &view) == 1);
    CHECK(strcmp(view.ref, finite_ref) == 0 && view.left == 2u && view.max_uses == 3u);
    CHECK(lock_pin_policy_get(&f2.policy, 1u, &view) == 1);
    CHECK(strcmp(view.ref, unlimited_ref) == 0 && view.max_uses == 0u && view.left == 0u);
    CHECK(fixture_auth(&f2, "246810", &c, NULL, 2000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 2u && r.left_after == 1u);
    CHECK(fixture_auth(&f2, "135790", &c, NULL, 2000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(fixture_auth(&f2, "9000123", &c, NULL, 2000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    CHECK(fixture_auth(&f2, "2468100", &c, NULL, 2000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);

    /* 消耗到剩余 1 次并重启。 */
    CHECK(fixture_auth(&f2, "246810", &c, NULL, 2000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(lock_pin_policy_export(&f2.policy, &r, &snap) == 1);
    CHECK(snap.count == 2u && snap.items[0].left == 1u);
    CHECK(real_policy_save(REAL_STORE_FILE_REM, &snap, 0) == 1);
    CHECK(lock_pin_policy_confirm_use(&f2.policy, &r) == 1);

    fixture_init(&f, "000123");
    CHECK(real_policy_load(REAL_STORE_FILE_REM, &snap) == 1);
    CHECK(lock_pin_policy_import(&f.policy, &snap) == 1);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1 && view.left == 1u);
    CHECK(fixture_auth(&f, "246810", &c, NULL, 3000u, &r) == LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(r.left_before == 1u && r.left_after == 0u);
    CHECK(lock_pin_policy_export(&f.policy, &r, &snap) == 1);
    CHECK(snap.count == 1u && strcmp(snap.items[0].ref, unlimited_ref) == 0);
    CHECK(snap.items[0].max_uses == 0u && snap.items[0].left == 0u);
    CHECK(real_policy_save(REAL_STORE_FILE_REM, &snap, 0) == 1);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r) == 1);
    CHECK(lock_pin_policy_count(&f.policy) == 1u);

    /* 最终重启：耗尽项不复活，不限项可重复用，防窥仍开。 */
    fixture_init(&f2, "000123");
    CHECK(real_policy_load(REAL_STORE_FILE_REM, &snap) == 1);
    CHECK(lock_pin_policy_import(&f2.policy, &snap) == 1);
    CHECK(lock_pin_policy_peek(&f2.policy) == 1);
    CHECK(lock_pin_policy_count(&f2.policy) == 1u);
    CHECK(lock_pin_policy_get(&f2.policy, 0u, &view) == 1);
    CHECK(strcmp(view.ref, unlimited_ref) == 0 && view.max_uses == 0u && view.left == 0u);
    CHECK(fixture_auth(&f2, "246810", &c, NULL, 4000u, &r) == LOCK_PIN_AUTH_DENIED);
    CHECK(fixture_auth(&f2, "135790", &c, NULL, 4000u, &r) == LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(fixture_auth(&f2, "9000123", &c, NULL, 4000u, &r) == LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    CHECK(fixture_auth(&f2, "2468100", &c, NULL, 4000u, &r) == LOCK_PIN_AUTH_DENIED);

    real_store_cleanup(REAL_STORE_FILE_REM);
}

/* B1：旧格式 LP1 固定向量兼容（docs/42 §3 B1）。
 * 覆盖 K、N、R 行；自造固定 ref / 截止秒 / 次数 / 余量 / 32 字节 verifier 与固定时钟。
 * 普通码 012345（盐 A1B2C3D4），有限临时码 004321（盐 11223344），不限临时码 009876（盐 55667788）。
 * 文本与校验值常量在测试外按旧版替身算法一次性生成后写死；不由待测序列化器回生成。 */
static void test_legacy_lp1_fixed_vector(void)
{
    static const char legacy[] =
        "LP1\n"
        "K 1\n"
        "N 2\n"
        "R t0123456789abcdef 1900000000 3 2 "
        "44332211b915612a001d1f900000000000000000000000000000000000000000\n"
        "R tfedcba9876543210 1900000000 0 0 "
        "88776655af62228cf2b1b2490000000000000000000000000000000000000000\n";
    static const char unknown[] = "LP3\nK 0\nN 0\n";
    static const uint8_t normal_bytes[LOCK_PIN_POLICY_VERIFIER_BYTES] =
    {
        0xD4u, 0xC3u, 0xB2u, 0xA1u, 0xA5u, 0x31u, 0x89u, 0x74u,
        0x20u, 0x4Fu, 0x91u, 0x24u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    static const uint8_t temp_finite_bytes[LOCK_PIN_POLICY_VERIFIER_BYTES] =
    {
        0x44u, 0x33u, 0x22u, 0x11u, 0xB9u, 0x15u, 0x61u, 0x2Au,
        0x00u, 0x1Du, 0x1Fu, 0x90u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    static const uint8_t temp_unlim_bytes[LOCK_PIN_POLICY_VERIFIER_BYTES] =
    {
        0x88u, 0x77u, 0x66u, 0x55u, 0xAFu, 0x62u, 0x22u, 0x8Cu,
        0xF2u, 0xB1u, 0xB2u, 0x49u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    pin_fixture_t f;
    lock_pin_policy_snapshot_t snap;
    lock_pin_policy_snapshot_t out;
    char enc[LOCK_PIN_POLICY_SNAPSHOT_MAX_BYTES];
    uint32_t len = 0u;
    uint8_t d[16];
    uint8_t n;
    lock_pin_clock_t c;
    lock_pin_verifier_t normal;
    lock_pin_auth_result_t r;
    lock_pin_temp_view_t view;

    printf("== B1 旧格式 LP1 固定向量兼容 ==\n");
    CHECK(LOCK_PIN_MIN_LEN == 6u);
    CHECK(LOCK_PIN_MAX_LEN == 12u);
    CHECK(LOCK_PIN_DEFAULT_LEN == 6u);
    CHECK(LOCK_PIN_INPUT_MAX == 16u);
    CHECK(LOCK_PIN_TEXT_CAP == 13u);

    CHECK(lock_pin_policy_snapshot_decode(&snap, legacy, (uint32_t)strlen(legacy)) == 1);
    CHECK(snap.peek_enabled == 1u && snap.count == 2u);
    CHECK(strcmp(snap.items[0].ref, "t0123456789abcdef") == 0);
    CHECK(snap.items[0].expire_sec == 1900000000u);
    CHECK(snap.items[0].max_uses == 3u && snap.items[0].left == 2u);
    CHECK(memcmp(snap.items[0].verifier.bytes, temp_finite_bytes,
                 LOCK_PIN_POLICY_VERIFIER_BYTES) == 0);
    CHECK(strcmp(snap.items[1].ref, "tfedcba9876543210") == 0);
    CHECK(snap.items[1].expire_sec == 1900000000u);
    CHECK(snap.items[1].max_uses == 0u && snap.items[1].left == 0u);
    CHECK(memcmp(snap.items[1].verifier.bytes, temp_unlim_bytes,
                 LOCK_PIN_POLICY_VERIFIER_BYTES) == 0);

    /* 旧格式仅按六位解释；再次写出使用 LP2 显式保存 pin_len=6，可无损往返。 */
    CHECK(snap.items[0].pin_len == 6u && snap.items[1].pin_len == 6u);
    CHECK(lock_pin_policy_snapshot_encode(&snap, enc, (uint32_t)sizeof(enc), &len) == 1);
    CHECK(strncmp(enc, "LP2\n", 4u) == 0);
    CHECK(strstr(enc, " 1900000000 3 2 6 44332211") != NULL);
    CHECK(strstr(enc, " 1900000000 0 0 6 88776655") != NULL);
    memset(&out, 0, sizeof(out));
    CHECK(lock_pin_policy_snapshot_decode(&out, enc, len) == 1);
    CHECK(snapshot_equal(&snap, &out) == 1);
    memset(&out, 0, sizeof(out));
    CHECK(lock_pin_policy_snapshot_decode(&out, unknown, (uint32_t)strlen(unknown)) == 0);

    memset(&f, 0, sizeof(f));
    f.verifier.salt = 0u;
    f.vif.ctx = &f.verifier;
    f.vif.generate = test_generate;
    f.vif.verify = test_verify;
    lock_pin_policy_init(&f.policy, 0);
    lock_pin_policy_bind_ifaces(&f.policy, &f.vif, NULL);
    memset(&normal, 0, sizeof(normal));
    memcpy(normal.bytes, normal_bytes, sizeof(normal_bytes));

    CHECK(lock_pin_policy_import(&f.policy, &snap) == 1);
    CHECK(lock_pin_policy_peek(&f.policy) == 1);
    CHECK(lock_pin_policy_count(&f.policy) == 2u);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1);
    CHECK(strcmp(view.ref, "t0123456789abcdef") == 0 && view.expire_sec == 1900000000u);
    CHECK(view.max_uses == 3u && view.left == 2u);
    CHECK(lock_pin_policy_get(&f.policy, 1u, &view) == 1);
    CHECK(strcmp(view.ref, "tfedcba9876543210") == 0 && view.max_uses == 0u && view.left == 0u);

    /* 普通码 012345 精确匹配（前导零）、错码与长度差异拒绝。 */
    n = digits_of("012345", d, (uint8_t)sizeof(d));
    c = clk(1899999990u, 1);
    CHECK(n == (uint8_t)LOCK_PIN_DEFAULT_LEN);
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 0u);
    n = digits_of("012346", d, (uint8_t)sizeof(d));
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);

    /* 有限临时码 004321：有效返回待扣 2->1；扣次确认后余量 1。 */
    n = digits_of("004321", d, (uint8_t)sizeof(d));
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_TEMP_FINITE);
    CHECK(strcmp(r.ref, "t0123456789abcdef") == 0 && r.left_before == 2u && r.left_after == 1u);
    CHECK(lock_pin_policy_export(&f.policy, &r, &out) == 1);
    CHECK(out.count == 2u && out.items[0].left == 1u);
    CHECK(lock_pin_policy_confirm_use(&f.policy, &r) == 1);
    CHECK(lock_pin_policy_get(&f.policy, 0u, &view) == 1 && view.left == 1u);

    /* 不限次临时码 009876：可重复授权，余量恒为 0。 */
    n = digits_of("009876", d, (uint8_t)sizeof(d));
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_TEMP_UNLIMITED);
    CHECK(strcmp(r.ref, "tfedcba9876543210") == 0 && r.left_before == 0u && r.left_after == 0u);
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_TEMP_UNLIMITED);

    /* 临时码失效：到达截止秒与时钟失信均直接拒绝（不回退防窥）；普通码不受时钟影响。 */
    n = digits_of("004321", d, (uint8_t)sizeof(d));
    c = clk(1900000000u, 1);
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_EXPIRED);
    c = clk(1899999990u, 0);
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_TEMP_TIME_UNTRUSTED);
    n = digits_of("012345", d, (uint8_t)sizeof(d));
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_NORMAL);

    /* 防窥（K 1）：仅普通码按连续窗口匹配；临时码混入更长输入不命中。 */
    c = clk(1899999990u, 1);
    n = digits_of("9901234566", d, (uint8_t)sizeof(d));
    CHECK(n == 10u);
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_NORMAL);
    CHECK(r.peek_used == 1u);
    n = digits_of("9900432166", d, (uint8_t)sizeof(d));
    CHECK(lock_pin_policy_authorize(&f.policy, d, n, &normal, 6u, &c, NULL, 0u, &r) ==
          LOCK_PIN_AUTH_DENIED);
    CHECK(r.deny_reason == LOCK_PIN_DENY_NO_MATCH);
}

int main(void)
{
    test_init_peek_default_and_persist();
    test_normal_pin_exact_and_input_guards();
    test_auth_gate_lockout_and_unlock_window();
    test_b1_one_time_and_restart();
    test_b2_time_boundaries_and_normal_still_works();
    test_b3_limited_unlimited_del_capacity();
    test_b4_peek();
    test_b4_key_input_16_and_single_failure();
    test_persistence_export_import_and_invalid();
    test_verifier_call_counts();
    test_exhausted_vs_unlimited_semantics();
    test_snapshot_codec_edges();
    test_real_file_finite_order_and_save_failure();
    test_real_file_40_one_time_and_restart();
    test_real_file_remaining_uses_and_peek_restore();
    test_legacy_lp1_fixed_vector();

    printf("test_lock_pin_policy: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    printf("B1: one-time temp denied after use/restart; save-fail preserves left\n");
    printf("B2: expire-1 allowed; expire/unsynced/rollback denied; normal still works\n");
    printf("B3: finite 2-use 3rd denied; unlimited repeat; ref del/clear; 32 cap\n");
    printf("B4: peek default off; on accepts 7..16 normal windows; temp mixed denied\n");
    printf("R2: verifier-call-count; exhausted-vs-unlimited; snapshot codec edges\n");
    printf("R2: real-file 40 one-time cycles/restart; save-fail order; remaining/peek restore\n");
    return (g_failures == 0) ? 0 : 1;
}
