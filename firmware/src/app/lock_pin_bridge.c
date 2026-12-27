#if defined(LOCK_INTEG) || defined(LOCK_PIN_BRIDGE_HOST_TEST)
/*
 * lock_pin_bridge.c — Agent 03「L2 密码策略接入」策略适配层实现。
 * 见 lock_pin_bridge.h。仅做 02 lock_access × 03 lock_pin_policy 的编排与字段桥接：
 *   - 密码/虚位/临时码判定一律调 03，不复制匹配逻辑；
 *   - 有限次扣次与整份策略快照落盘一律调 02，不自行落盘、不维护第二套计数；
 *   - 本地锁定/开锁窗口仍由 01 lock_auth 负责，本层只给 granted / count_failure 指示。
 */
#include <string.h>

#include "lock_pin_bridge.h"

/* ---------------- 03 校验器：复用 02 的 PIN 加盐摘要（不落盘明文） ---------------- */

/* 临时码校验值固定盐；普通码校验值用 02 的 pin_salt。
 * verify 从 verifier 前 4 字节取盐再摘要比对，故两者用同一算法即可互认。 */
static const uint8_t s_temp_salt[LOCK_ACCESS_PIN_SALT_LEN] = { 1u, 2u, 3u, 4u };

static int br_vgen(void *ctx, const uint8_t *digits, uint8_t len, lock_pin_verifier_t *out)
{
    (void)ctx;
    if ((digits == NULL) || (out == NULL)) { return 0; }
    memset(out, 0, sizeof(*out));
    memcpy(out->bytes, s_temp_salt, LOCK_ACCESS_PIN_SALT_LEN);
    lock_access_pin_digest(s_temp_salt, digits, len, &out->bytes[LOCK_ACCESS_PIN_SALT_LEN]);
    return 1;
}

static int br_vver(void *ctx, const lock_pin_verifier_t *verifier,
                   const uint8_t *digits, uint8_t len)
{
    lock_pin_verifier_t t;
    uint8_t salt[LOCK_ACCESS_PIN_SALT_LEN];

    (void)ctx;
    if ((verifier == NULL) || (digits == NULL)) { return 0; }
    memcpy(salt, verifier->bytes, LOCK_ACCESS_PIN_SALT_LEN);
    memset(&t, 0, sizeof(t));
    memcpy(t.bytes, salt, LOCK_ACCESS_PIN_SALT_LEN);
    lock_access_pin_digest(salt, digits, len, &t.bytes[LOCK_ACCESS_PIN_SALT_LEN]);
    return (memcmp(t.bytes, verifier->bytes, sizeof(t.bytes)) == 0) ? 1 : 0;
}

/* ---------------- 内部确定性随机源（演示/主机；生产由 01 注入真随机） ---------------- */

static int br_fill(void *ctx, uint8_t *out, uint32_t len)
{
    uint32_t *seq = (uint32_t *)ctx;
    uint32_t i;

    if ((seq == NULL) || (out == NULL)) { return 0; }
    for (i = 0u; i < len; i++)
    {
        *seq += 1u;
        out[i] = (uint8_t)(((*seq) * 131u + 0x9Eu + i * 7u) & 0xFFu);
    }
    return 1;
}

/* ---------------- 02 普通码校验值 → 03 verifier ---------------- */

/* 当 02 已配置普通码时，用其 selsalt+digest 构造 verifier 并输出实际长度；
 * 否则返回 0（全 0，不匹配任何码，*out_len=0）。 */
static int br_normal_verifier(const lock_access_t *acc, lock_pin_verifier_t *out,
                              uint8_t *out_len)
{
    if (out_len != NULL) { *out_len = 0u; }
    if (out == NULL) { return 0; }
    memset(out, 0, sizeof(*out));
    if ((acc == NULL) || (acc->pin_set == 0u)) { return 0; }
    if ((acc->pin_len < (uint8_t)LOCK_PIN_MIN_LEN) ||
        (acc->pin_len > (uint8_t)LOCK_PIN_MAX_LEN)) { return 0; }
    memcpy(out->bytes, acc->pin_salt, LOCK_ACCESS_PIN_SALT_LEN);
    memcpy(&out->bytes[LOCK_ACCESS_PIN_SALT_LEN], acc->pin_digest, LOCK_ACCESS_PIN_DIGEST_LEN);
    if (out_len != NULL) { *out_len = acc->pin_len; }
    return 1;
}

/* ---------------- 03 ↔ 02 完整策略快照字段桥接（字段一一对应） ---------------- */

static void br_to_access(const lock_pin_policy_snapshot_t *in, lock_access_policy_snapshot_t *out)
{
    uint8_t i;

    memset(out, 0, sizeof(*out));
    out->peek_enabled = (uint8_t)((in->peek_enabled != 0u) ? 1u : 0u);
    out->count = in->count;
    for (i = 0u; i < in->count; i++)
    {
        memcpy(out->items[i].ref, in->items[i].ref, sizeof(out->items[i].ref));
        out->items[i].expire_sec = in->items[i].expire_sec;
        out->items[i].max_uses = in->items[i].max_uses;
        out->items[i].left = in->items[i].left;
        out->items[i].pin_len = in->items[i].pin_len;
        memcpy(out->items[i].verifier, in->items[i].verifier.bytes, LOCK_ACCESS_VERIFIER_BYTES);
    }
}

static void br_from_access(const lock_access_policy_snapshot_t *in, lock_pin_policy_snapshot_t *out)
{
    uint8_t i;

    memset(out, 0, sizeof(*out));
    out->peek_enabled = (uint8_t)((in->peek_enabled != 0u) ? 1u : 0u);
    out->count = in->count;
    for (i = 0u; i < in->count; i++)
    {
        memcpy(out->items[i].ref, in->items[i].ref, sizeof(out->items[i].ref));
        out->items[i].expire_sec = in->items[i].expire_sec;
        out->items[i].max_uses = in->items[i].max_uses;
        out->items[i].left = in->items[i].left;
        out->items[i].pin_len = in->items[i].pin_len;
        memcpy(out->items[i].verifier.bytes, in->items[i].verifier, LOCK_PIN_POLICY_VERIFIER_BYTES);
    }
}

/* ---------------- 绑定与初始化 ---------------- */

void lock_pin_bridge_init(lock_pin_bridge_t *b, lock_pin_policy_t *pin, lock_access_t *access)
{
    lock_pin_verifier_if_t vif;
    lock_pin_random_if_t rif;

    if (b == NULL) { return; }
    memset(b, 0, sizeof(*b));
    b->pin = pin;
    b->access = access;
    b->rand_seq = 0u;

    vif.ctx = NULL;
    vif.generate = br_vgen;
    vif.verify = br_vver;
    rif.ctx = &b->rand_seq;
    rif.fill = br_fill;
    lock_pin_policy_bind_ifaces(pin, &vif, &rif);
}

void lock_pin_bridge_bind_random(lock_pin_bridge_t *b, const lock_pin_random_if_t *random)
{
    lock_pin_verifier_if_t vif;

    if ((b == NULL) || (b->pin == NULL) || (random == NULL)) { return; }
    vif.ctx = NULL;
    vif.generate = br_vgen;
    vif.verify = br_vver;
    lock_pin_policy_bind_ifaces(b->pin, &vif, random);
}

/* ---------------- 持久化就绪判定（有限码授权前置） ---------------- */

/* 持久模式就绪：需绑定 store 且提供 write 回调。
 * 02 对 NULL store / 无 write 的 flush 返回 OK 是演示语义，桥接层不能据此认为已落盘，
 * 否则有限码会在未落盘情况下被放行（独立验收探针即复现此点）。 */
static int br_persist_ready(const lock_access_t *acc)
{
    return ((acc != NULL) && (acc->store != NULL) && (acc->store->write != NULL)) ? 1 : 0;
}

/* ---------------- 启动恢复与落盘同步（受保护的调用方工作区，栈仅指针级） ---------------- */

int lock_pin_bridge_load(lock_pin_bridge_t *b)
{
    lock_access_rc_t rc;

    if ((b == NULL) || (b->pin == NULL) || (b->access == NULL)) { return (int)LOCK_ACCESS_ERR_ARG; }
    if (b->ws_busy != 0u) { return (int)LOCK_ACCESS_ERR_STATE; } /* 重入保护：不破坏工作区 */
    b->ws_busy = 1u;

    rc = lock_access_policy_load(b->access, &b->w_acc);
    if (rc != LOCK_ACCESS_OK) { b->ws_busy = 0u; return (int)rc; }
    br_from_access(&b->w_acc, &b->w_pin);
    if (lock_pin_policy_import(b->pin, &b->w_pin) != 1)
    {
        b->ws_busy = 0u;
        return (int)LOCK_ACCESS_ERR_FORMAT;
    }
    b->ws_busy = 0u;
    return 0;
}

lock_access_rc_t lock_pin_bridge_sync_store(lock_pin_bridge_t *b,
                                            const lock_pin_auth_result_t *pending)
{
    lock_access_rc_t rc;

    if ((b == NULL) || (b->pin == NULL) || (b->access == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (b->ws_busy != 0u) { return LOCK_ACCESS_ERR_STATE; } /* 重入保护 */
    b->ws_busy = 1u;

    if (lock_pin_policy_export(b->pin, pending, &b->w_pin) != 1)
    {
        b->ws_busy = 0u;
        return LOCK_ACCESS_ERR_STATE;
    }
    br_to_access(&b->w_pin, &b->w_acc);
    rc = lock_access_policy_store(b->access, &b->w_acc);
    b->ws_busy = 0u;
    return rc;
}

/* ---------------- 认证一次提交（先落盘核销、成功才授权） ---------------- */

lock_pin_auth_decision_t lock_pin_bridge_authenticate(
    lock_pin_bridge_t *b,
    const uint8_t *digits, uint8_t len,
    const lock_pin_clock_t *clock,
    const lock_auth_t *auth,
    uint32_t now_ms,
    lock_pin_bridge_result_t *out)
{
    lock_pin_verifier_t nv;
    const lock_pin_verifier_t *nvp = NULL;
    uint8_t nlen = 0u;
    lock_pin_auth_result_t r;
    lock_access_rc_t crc;

    if (out != NULL) { memset(out, 0, sizeof(*out)); }
    if ((b == NULL) || (b->pin == NULL) || (b->access == NULL) || (out == NULL))
    {
        if (out != NULL) { out->decision = LOCK_PIN_AUTH_DENIED; }
        return LOCK_PIN_AUTH_DENIED;
    }

    if (br_normal_verifier(b->access, &nv, &nlen) != 0) { nvp = &nv; }

    out->decision = lock_pin_policy_authorize(b->pin, digits, len, nvp, nlen,
                                              clock, auth, now_ms, &r);
    out->deny_reason = r.deny_reason;
    memcpy(out->ref, r.ref, sizeof(out->ref));
    out->left_before = r.left_before;
    out->left_after = r.left_after;

    switch (out->decision)
    {
    case LOCK_PIN_AUTH_NORMAL:
    case LOCK_PIN_AUTH_TEMP_UNLIMITED:
        out->granted = 1u;
        break;

    case LOCK_PIN_AUTH_TEMP_FINITE:
        /* 持久模式前置：未绑定 store / 无 write 回调 → 不得授权有限码（02 flush 对 NULL store
         * 返回 OK 是演示语义，桥接层须先拦截，否则未落盘也会放行）。 */
        if (br_persist_ready(b->access) == 0)
        {
            out->granted = 0u;
            out->store_error = 1u;
            break;
        }
        /* 先 02 真实落盘核销（不依赖管理员在线），成功才 confirm 与授权。 */
        crc = lock_access_temp_consume(b->access, r.ref, r.left_before, r.left_after);
        if (crc != LOCK_ACCESS_OK)
        {
            out->granted = 0u;
            out->store_error = 1u; /* 未知/失败写入结果：不放行、不 confirm、不计密码失败 */
            break;
        }
        if (lock_pin_policy_confirm_use(b->pin, &r) != 1)
        {
            /* 落盘已扣但内存确认失败（理论并发）：保守不放行，仍需 01 核对余量。 */
            out->granted = 0u;
            out->store_error = 1u;
            break;
        }
        out->granted = 1u;
        break;

    case LOCK_PIN_AUTH_DENIED:
        out->count_failure = 1u; /* 一次提交只记一次失败，由 01 调 lock_auth_attempt(...,0) */
        break;

    case LOCK_PIN_AUTH_IGNORED_LOCKED:
    case LOCK_PIN_AUTH_IGNORED_UNLOCKED:
    default:
        out->count_failure = 0u; /* 锁定中/开锁窗口内：不匹配、不续期、不计失败 */
        break;
    }
    return out->decision;
}

/* ---------------- 管理便捷：增删/防窥（变更后整份快照落盘，失败回滚） ---------------- */

lock_pin_temp_status_t lock_pin_bridge_temp_add(
    lock_pin_bridge_t *b,
    const uint8_t *pin_digits, uint8_t pin_len,
    uint32_t expire_sec, uint16_t max_uses,
    const lock_pin_clock_t *clock,
    lock_pin_temp_view_t *created,
    lock_access_rc_t *store_rc)
{
    lock_pin_verifier_t nv;
    lock_pin_temp_view_t local;
    lock_pin_temp_status_t st;
    lock_access_rc_t rc;
    uint8_t nlen = 0u;

    if (store_rc != NULL) { *store_rc = LOCK_ACCESS_OK; }
    if ((b == NULL) || (b->pin == NULL) || (b->access == NULL)) { return LOCK_PIN_TEMP_ERR_PARAM; }

    (void)br_normal_verifier(b->access, &nv, &nlen); /* 未设普通码时为全 0/nlen=0，不误判重复 */
    st = lock_pin_policy_temp_add(b->pin, pin_digits, pin_len, expire_sec, max_uses,
                                  clock, &nv, nlen, &local);
    if (st != LOCK_PIN_TEMP_OK)
    {
        return st;
    }
    rc = lock_pin_bridge_sync_store(b, NULL);
    if (rc != LOCK_ACCESS_OK)
    {
        (void)lock_pin_policy_temp_del(b->pin, local.ref); /* 回滚内存新增项 */
        if (store_rc != NULL) { *store_rc = rc; }
        return st;
    }
    if (created != NULL) { *created = local; }
    return st;
}

lock_pin_temp_status_t lock_pin_bridge_temp_del(lock_pin_bridge_t *b, const char *ref,
                                                lock_access_rc_t *store_rc)
{
    lock_pin_temp_status_t st;
    lock_access_rc_t rc;

    if (store_rc != NULL) { *store_rc = LOCK_ACCESS_OK; }
    if ((b == NULL) || (b->pin == NULL) || (b->access == NULL)) { return LOCK_PIN_TEMP_ERR_PARAM; }

    st = lock_pin_policy_temp_del(b->pin, ref);
    if (st != LOCK_PIN_TEMP_OK) { return st; }

    rc = lock_pin_bridge_sync_store(b, NULL);
    if (rc != LOCK_ACCESS_OK)
    {
        /* 落盘失败：02 policy_store 已回滚内存 acc->policy（仍含该项）；从 acc 重新 load
         * 恢复 03 内存，删除不生效。无需额外整表备份（栈降为指针级）。 */
        (void)lock_pin_bridge_load(b);
        if (store_rc != NULL) { *store_rc = rc; }
    }
    return st;
}

/* ---------------- 临时码列表 / 按索引详情 / 清空（TEMPPW LIST / 详情 / CLR） ---------------- */

uint8_t lock_pin_bridge_temp_count(lock_pin_bridge_t *b, const lock_pin_clock_t *clock)
{
    if ((b == NULL) || (b->pin == NULL)) { return 0u; }
    if (clock != NULL) { (void)lock_pin_policy_prune(b->pin, clock); } /* 过期/耗尽清理仅改内存 */
    return lock_pin_policy_count(b->pin);
}

int lock_pin_bridge_temp_get(lock_pin_bridge_t *b, const lock_pin_clock_t *clock,
                             uint8_t index, lock_pin_temp_view_t *out)
{
    if ((b == NULL) || (b->pin == NULL) || (out == NULL)) { return 0; }
    if (clock != NULL) { (void)lock_pin_policy_prune(b->pin, clock); }
    return lock_pin_policy_get(b->pin, index, out);
}

lock_access_rc_t lock_pin_bridge_temp_clear(lock_pin_bridge_t *b)
{
    lock_access_rc_t rc;

    if ((b == NULL) || (b->pin == NULL) || (b->access == NULL)) { return LOCK_ACCESS_ERR_ARG; }

    lock_pin_policy_temp_clear(b->pin);
    rc = lock_pin_bridge_sync_store(b, NULL);
    if (rc != LOCK_ACCESS_OK)
    {
        /* 落盘失败：02 policy_store 已回滚（仍含原临时码）；从 acc 重新 load 恢复 03 内存，
         * 清空不生效，保留旧快照。 */
        (void)lock_pin_bridge_load(b);
    }
    return rc;
}

int lock_pin_bridge_set_peek(lock_pin_bridge_t *b, int enabled)
{
    lock_access_rc_t rc;

    if ((b == NULL) || (b->pin == NULL) || (b->access == NULL)) { return (int)LOCK_ACCESS_ERR_ARG; }
    if (lock_pin_policy_set_peek(b->pin, enabled) != 0) { return (int)LOCK_ACCESS_ERR_ARG; }

    rc = lock_pin_bridge_sync_store(b, NULL);
    if (rc != LOCK_ACCESS_OK)
    {
        (void)lock_pin_bridge_load(b); /* 落盘失败：从 acc 回滚防窥设置 */
        return (int)rc;
    }
    return 0;
}

int lock_pin_bridge_normal_conflict(const lock_pin_bridge_t *b,
                                    const uint8_t *digits, uint8_t len)
{
    uint8_t i;

    if ((b == NULL) || (b->pin == NULL) || (digits == NULL))
    {
        return 1; /* 参数不可判定：保守拒绝 */
    }
    if ((len < (uint8_t)LOCK_PIN_MIN_LEN) || (len > (uint8_t)LOCK_PIN_MAX_LEN))
    {
        return 1;
    }
    for (i = 0u; i < b->pin->count; i++)
    {
        const lock_pin_temp_record_t *rec = &b->pin->items[i];

        if (rec->pin_len > len)
        {
            /* 仍保存更长临时码且仅凭校验值不能排除“包含完整新普通码”：保守拒绝。 */
            return 1;
        }
        if (rec->pin_len == len)
        {
            lock_pin_verifier_t v;

            if ((br_vgen(NULL, digits, len, &v) != 0) &&
                (memcmp(v.bytes, rec->verifier.bytes, sizeof(v.bytes)) == 0))
            {
                return 1; /* 与同长有效临时码同值 */
            }
        }
        /* rec->pin_len < len：更短临时码不可能包含完整新普通码，不构成冲突。 */
    }
    return 0;
}

#endif /* LOCK_INTEG || LOCK_PIN_BRIDGE_HOST_TEST */
