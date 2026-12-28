#if defined(LOCK_INTEG) || defined(LOCK_ACCESS_HOST_TEST) || defined(LOCK_ACCESS_INTEG)
/*
 * lock_access — 人员权限、动态凭据、临时码策略与模拟持久化实现（纯 C）。
 * 说明见 lock_access.h。整改要点（2026-12-26 联合验收）：
 *   - init 严格区分：NOTFOUND 才装演示数据；路径/读取/格式/版本错误一律失败且不启用默认凭据；
 *   - 写失败保留旧快照（写临时副本 + 原子 rename，绝不先删旧文件）；
 *   - 临时码内部扣次走 lock_access_temp_consume，不依赖管理员在线；管理增改仍需登录；
 *   - 临时码持久化完整策略快照（ref/截止/上限/余量/校验值/防窥），全量替换释放容量；
 *   - 人员删除回收槽位，编号进入 used_ids 历史不可复用；
 *   - 姓名按 UTF-8 码点（≤24）与合法字符集校验；ref 必须 't'+小写十六进制。
 *
 * 快照文本格式（LA2 版本，逐行 LF；另兼容读取旧 LA1）：
 *   LA2                         版本行（必须为第一个非空行）
 *   NU <next_user_id>           本地分配高水位
 *   EC <event_cursor>           事件游标（接收端已提交游标）
 *   EL <last_id> <evicted_through> 设备事件号高水位（05 export/restore；旧快照缺省 0）
 *   PS <8hex salt> / PD <16hex> 普通 PIN 盐与摘要（按实际长度计算，兼容旧六位向量）
 *   PSET <0|1> / PB <user>      是否设置 PIN / PIN 归属
 *   PK <0|1>                    防窥开关
 *   PL <pin_len>                普通 PIN 实际长度 6～12（LA1 旧快照按 6 解释）
 *   USED <userId>               已分配编号历史（每行一个，防复用）
 *   P <userId> <status> <name>  人员（name 在行尾，可含空格）
 *   C <UIDhex> <userId>         卡片（userId 0=未绑定）
 *   F <page> <userId>           指纹页号
 *   TR <ref> <expire> <max> <left> <pin_len> <verifier64hex> 临时码策略记录
 *                                （LA2 显式保存 pin_len；LA1 旧记录按 6 解释）
 */
#include <stddef.h>
#include <string.h>
#include <stdio.h>

#include "lock_access.h"

static const uint8_t s_demo_salt[LOCK_ACCESS_PIN_SALT_LEN] = { 0x11u, 0x22u, 0x33u, 0x44u };
static const uint8_t s_demo_pin[LOCK_ACCESS_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 6u };
static const uint8_t s_demo_cards[4][4] =
{
    { 0x93u, 0x6Au, 0x65u, 0x16u },
    { 0x53u, 0x3Au, 0x58u, 0x16u },
    { 0x43u, 0x1Fu, 0x64u, 0x16u },
    { 0x43u, 0xC0u, 0x56u, 0x16u }
};

static char s_iobuf[LOCK_ACCESS_SNAPSHOT_MAX];
static lock_access_temp_record_t s_policy_bak[LOCK_ACCESS_MAX_TEMPS]; /* policy_store 整表回滚备份（静态，避免 ~2KB 栈；单实例/单任务访问） */

/* ------------------------------------------------------------------ */
/* PIN 摘要                                                            */
/* ------------------------------------------------------------------ */

void lock_access_pin_digest(const uint8_t salt[LOCK_ACCESS_PIN_SALT_LEN],
                            const uint8_t *digits, uint8_t len,
                            uint8_t out[LOCK_ACCESS_PIN_DIGEST_LEN])
{
    uint64_t h = 1469598103934665603ULL;
    uint8_t i;
    uint16_t it;

    if (out == NULL) { return; }
    for (it = 0u; it < 1000u; it++)
    {
        for (i = 0u; i < (uint8_t)LOCK_ACCESS_PIN_SALT_LEN; i++)
        {
            h ^= (uint64_t)((salt != NULL) ? salt[i] : 0u);
            h *= 1099511628211ULL;
        }
        for (i = 0u; i < len; i++)
        {
            h ^= (uint64_t)((digits != NULL) ? digits[i] : 0u);
            h *= 1099511628211ULL;
        }
        h ^= (uint64_t)it;
        h *= 1099511628211ULL;
    }
    for (i = 0u; i < (uint8_t)LOCK_ACCESS_PIN_DIGEST_LEN; i++)
    {
        out[i] = (uint8_t)((h >> (8u * (uint32_t)(7u - i))) & 0xFFu);
    }
}

/* ------------------------------------------------------------------ */
/* 校验工具：姓名 / ref                                                */
/* ------------------------------------------------------------------ */

/* UTF-8 码点计数并校验字符集：ASCII 仅允许字母/数字/空格/'_'/'.'/'-'；非 ASCII 视为字母放宽。 */
static int name_valid(const char *name)
{
    const uint8_t *p;
    size_t len;
    uint32_t cps = 0u;

    if (name == NULL) { return 0; }
    len = strlen(name);
    if ((len == 0u) || (len > (size_t)LOCK_ACCESS_NAME_BYTES)) { return 0; }
    /* 不允许首尾空格（docs/04 §3.1：1～24 码点，不允许首尾空格，不截断）。 */
    if ((name[0] == ' ') || (name[len - 1u] == ' ')) { return 0; }
    p = (const uint8_t *)name;
    while (*p != 0u)
    {
        uint8_t c = *p;
        uint32_t cp;
        uint32_t min_cp;
        int extra;
        int k;

        if (c < 0x80u) { cp = c; extra = 0; min_cp = 0u; }
        else if ((c & 0xE0u) == 0xC0u) { cp = c & 0x1Fu; extra = 1; min_cp = 0x80u; }
        else if ((c & 0xF0u) == 0xE0u) { cp = c & 0x0Fu; extra = 2; min_cp = 0x800u; }
        else if ((c & 0xF8u) == 0xF0u) { cp = c & 0x07u; extra = 3; min_cp = 0x10000u; }
        else { return 0; }

        for (k = 0; k < extra; k++)
        {
            p++;
            if ((*p & 0xC0u) != 0x80u) { return 0; }
            cp = (cp << 6) | (uint32_t)(*p & 0x3Fu);
        }
        if ((cp < min_cp) || (cp > 0x10FFFFu) || ((cp >= 0xD800u) && (cp <= 0xDFFFu)))
        {
            return 0; /* 非法 UTF-8（超长编码/代理区/越界） */
        }
        if (cp < 0x80u)
        {
            int ok = ((cp >= 'A') && (cp <= 'Z')) || ((cp >= 'a') && (cp <= 'z')) ||
                     ((cp >= '0') && (cp <= '9')) || (cp == ' ') ||
                     (cp == '_') || (cp == '.') || (cp == '-');
            if (!ok) { return 0; }
        }
        /* 非 ASCII（>=0x80）按字母放行，覆盖中文等 Unicode 姓名。 */
        cps++;
        if (cps > (uint32_t)LOCK_ACCESS_NAME_POINTS) { return 0; }
        p++;
    }
    return (cps >= 1u) ? 1 : 0;
}

static int hex_nib(char c)
{
    if ((c >= '0') && (c <= '9')) { return (int)(c - '0'); }
    if ((c >= 'a') && (c <= 'f')) { return (int)(c - 'a') + 10; }
    if ((c >= 'A') && (c <= 'F')) { return (int)(c - 'A') + 10; }
    return -1;
}

/* ref = 't' + 16 位小写十六进制。 */
static int ref_valid(const char *ref)
{
    uint32_t i;

    if (ref == NULL) { return 0; }
    if (strlen(ref) != (size_t)LOCK_ACCESS_TEMP_REF_LEN) { return 0; }
    if (ref[0] != 't') { return 0; }
    for (i = 1u; i < (uint32_t)LOCK_ACCESS_TEMP_REF_LEN; i++)
    {
        char c = ref[i];
        if (!(((c >= '0') && (c <= '9')) || ((c >= 'a') && (c <= 'f'))))
        {
            return 0; /* 仅小写 hex */
        }
    }
    return 1;
}

static int uid_len_valid(uint8_t uid_len)
{
    return (uid_len == 4u) || (uid_len == 7u) || (uid_len == 10u);
}

/* 临时码记录合法性：与 03 lock_pin_policy_snapshot_validate 完全一致。
 * 拒绝：非法 ref、expire_sec==0、有限项 left==0 或 left>max_uses、不限项 left!=0。 */
static int temp_record_valid(const lock_access_temp_record_t *r)
{
    if (r == NULL) { return 0; }
    if (!ref_valid(r->ref)) { return 0; }
    if (r->expire_sec == 0u) { return 0; }
    if ((r->pin_len < (uint8_t)LOCK_PIN_MIN_LEN) ||
        (r->pin_len > (uint8_t)LOCK_PIN_MAX_LEN)) { return 0; }
    if (r->max_uses == 0u)
    {
        if (r->left != 0u) { return 0; } /* 不限次：left 恒为 0 */
    }
    else
    {
        if ((r->left == 0u) || (r->left > r->max_uses)) { return 0; } /* 有限：1..max */
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 基础容器操作                                                        */
/* ------------------------------------------------------------------ */

static void acc_reset(lock_access_t *acc) { memset(acc, 0, sizeof(*acc)); }

static int require_admin(const lock_access_t *acc)
{
    return (acc != NULL) && (acc->admin_online != 0u);
}

static int person_index(const lock_access_t *acc, uint32_t user_id)
{
    uint16_t i;

    if (user_id == 0u) { return -1; }
    for (i = 0u; i < acc->person_count; i++)
    {
        if (acc->persons[i].user_id == user_id) { return (int)i; }
    }
    return -1;
}

static int card_index(const lock_access_t *acc, const uint8_t *uid, uint8_t uid_len)
{
    uint16_t i;

    if ((uid == NULL) || !uid_len_valid(uid_len)) { return -1; }
    for (i = 0u; i < acc->card_count; i++)
    {
        if ((acc->cards[i].uid_len == uid_len) &&
            (memcmp(acc->cards[i].uid, uid, uid_len) == 0)) { return (int)i; }
    }
    return -1;
}

static int fp_index(const lock_access_t *acc, uint16_t page)
{
    uint16_t i;

    for (i = 0u; i < acc->fp_count; i++)
    {
        if (acc->fps[i].page == page) { return (int)i; }
    }
    return -1;
}

/* 绑定目标检查（v0.6.0）：0=未绑定（由调用方决定是否允许）；仅 ACTIVE 人员可被绑定；
 * 不存在/已删除返回 NOTFOUND（协议 13），停用返回 CONFLICT（协议 10）。 */
static lock_access_rc_t bind_target_check(const lock_access_t *acc, uint32_t user_id)
{
    int idx;

    if (user_id == 0u) { return LOCK_ACCESS_OK; }
    idx = person_index(acc, user_id);
    if ((idx < 0) || (acc->persons[idx].status == (uint8_t)LOCK_ACCESS_PERSON_DELETED))
    {
        return LOCK_ACCESS_ERR_NOTFOUND;
    }
    if (acc->persons[idx].status != (uint8_t)LOCK_ACCESS_PERSON_ACTIVE)
    {
        return LOCK_ACCESS_ERR_CONFLICT; /* 停用人员禁止绑定 */
    }
    return LOCK_ACCESS_OK;
}

/* 当前归属是否停用人员：停用人员的凭据禁止 DEL、解绑或改绑（返回 10）。 */
static int owner_is_disabled(const lock_access_t *acc, uint32_t user_id)
{
    int idx;

    if (user_id == 0u) { return 0; }
    idx = person_index(acc, user_id);
    return ((idx >= 0) &&
            (acc->persons[idx].status == (uint8_t)LOCK_ACCESS_PERSON_DISABLED)) ? 1 : 0;
}

/* 认证裁决用：0=未绑定允许；非零必须有该人员记录且状态为 ACTIVE。
 * 非零归属查无此人、已删除、停用或未知状态一律拒绝，绝不回退为未绑定。 */
static int person_authorized(const lock_access_t *acc, uint32_t user_id)
{
    int idx;

    if (user_id == 0u) { return 1; }
    idx = person_index(acc, user_id);
    if (idx < 0) { return 0; }
    return (acc->persons[idx].status == (uint8_t)LOCK_ACCESS_PERSON_ACTIVE) ? 1 : 0;
}

static int policy_index(const lock_access_t *acc, const char *ref)
{
    uint16_t i;

    if (ref == NULL) { return -1; }
    for (i = 0u; i < acc->policy_count; i++)
    {
        if (strcmp(acc->policy[i].ref, ref) == 0) { return (int)i; }
    }
    return -1;
}

static int used_contains(const lock_access_t *acc, uint32_t id)
{
    uint16_t i;

    for (i = 0u; i < acc->used_count; i++)
    {
        if (acc->used_ids[i] == id) { return 1; }
    }
    return 0;
}

static int used_add(lock_access_t *acc, uint32_t id)
{
    if (used_contains(acc, id)) { return 0; }
    if (acc->used_count >= (uint16_t)LOCK_ACCESS_MAX_USED_IDS) { return -1; }
    acc->used_ids[acc->used_count++] = id;
    return 0;
}

static void person_remove_at(lock_access_t *acc, uint16_t idx)
{
    uint16_t i;

    if (idx >= acc->person_count) { return; }
    for (i = idx; (uint16_t)(i + 1u) < acc->person_count; i++)
    {
        acc->persons[i] = acc->persons[i + 1u];
    }
    acc->person_count--;
    memset(&acc->persons[acc->person_count], 0, sizeof(lock_access_person_t));
}

static void card_remove_at(lock_access_t *acc, uint16_t idx)
{
    uint16_t i;

    if (idx >= acc->card_count) { return; }
    for (i = idx; (uint16_t)(i + 1u) < acc->card_count; i++)
    {
        acc->cards[i] = acc->cards[i + 1u];
    }
    acc->card_count--;
    memset(&acc->cards[acc->card_count], 0, sizeof(lock_access_card_t));
}

static void fp_remove_at(lock_access_t *acc, uint16_t idx)
{
    uint16_t i;

    if (idx >= acc->fp_count) { return; }
    for (i = idx; (uint16_t)(i + 1u) < acc->fp_count; i++)
    {
        acc->fps[i] = acc->fps[i + 1u];
    }
    acc->fp_count--;
    memset(&acc->fps[acc->fp_count], 0, sizeof(lock_access_fp_t));
}

static void policy_remove_at(lock_access_t *acc, uint16_t idx)
{
    uint16_t i;

    if (idx >= acc->policy_count) { return; }
    for (i = idx; (uint16_t)(i + 1u) < acc->policy_count; i++)
    {
        acc->policy[i] = acc->policy[i + 1u];
    }
    acc->policy_count--;
    memset(&acc->policy[acc->policy_count], 0, sizeof(lock_access_temp_record_t));
}

static int card_insert(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len, uint32_t user_id)
{
    lock_access_card_t *c;

    if (acc->card_count >= (uint16_t)LOCK_ACCESS_MAX_CARDS) { return -1; }
    c = &acc->cards[acc->card_count];
    memset(c, 0, sizeof(*c));
    memcpy(c->uid, uid, uid_len);
    c->uid_len = uid_len;
    c->user_id = user_id;
    acc->card_count++;
    return 0;
}

static int fp_insert(lock_access_t *acc, uint16_t page, uint32_t user_id)
{
    lock_access_fp_t *f;

    if (acc->fp_count >= (uint16_t)LOCK_ACCESS_MAX_FPS) { return -1; }
    f = &acc->fps[acc->fp_count];
    f->page = page;
    f->user_id = user_id;
    acc->fp_count++;
    return 0;
}

/* 演示初始数据：4 张演示卡（未绑定）+ 默认 PIN（未绑定）+ 指纹页 0（未绑定）+ 空人员。
 * 指纹页 0 与演示卡同属“未绑定但有效”的演示凭据：整机识别 M2_FINGER 录入页 0，
 * 撤销页 0（fp_remove + flush）后重启不复活。 */
static void demo_load(lock_access_t *acc)
{
    uint32_t i;

    acc->next_user_id = 100u;
    acc->event_cursor = 0u;
    memcpy(acc->pin_salt, s_demo_salt, LOCK_ACCESS_PIN_SALT_LEN);
    lock_access_pin_digest(s_demo_salt, s_demo_pin, (uint8_t)LOCK_ACCESS_PIN_LEN, acc->pin_digest);
    acc->pin_len = (uint8_t)LOCK_PIN_DEFAULT_LEN;
    acc->pin_set = 1u;
    acc->pin_bound_user = 0u;
    acc->admin_online = 0u;
    acc->peek_enabled = 0u;
    for (i = 0u; i < 4u; i++) { (void)card_insert(acc, s_demo_cards[i], 4u, 0u); }
    (void)fp_insert(acc, 0u, 0u);
}

/* ------------------------------------------------------------------ */
/* 生命周期与持久化                                                    */
/* ------------------------------------------------------------------ */

lock_access_rc_t lock_access_init(lock_access_t *acc, const lock_access_store_t *store)
{
    int rc;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    acc_reset(acc);
    acc->store = store;
    acc->persistent = (store != NULL) ? 1u : 0u; /* store!=NULL 即持久模式 */

    if (store == NULL)
    {
        demo_load(acc); /* 显式无后端 = 纯内存演示（测试用） */
        return LOCK_ACCESS_OK;
    }
    if (store->read == NULL)
    {
        return LOCK_ACCESS_ERR_STORE; /* 持久模式后端缺读：不静默装演示 */
    }

    rc = store->read(store->ctx, s_iobuf, (uint32_t)sizeof(s_iobuf), NULL);
    if (rc == LOCK_ACCESS_STORE_NOTFOUND)
    {
        demo_load(acc); /* 快照确实不存在 = 首次启动 */
        return LOCK_ACCESS_OK;
    }
    if (rc != LOCK_ACCESS_STORE_OK)
    {
        return LOCK_ACCESS_ERR_STORE; /* 路径错误 / 读取失败：保持空，不启用默认凭据 */
    }
    return lock_access_deserialize(acc, s_iobuf, (uint32_t)strlen(s_iobuf));
}

lock_access_rc_t lock_access_load(lock_access_t *acc)
{
    const lock_access_store_t *store;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    store = acc->store;
    return lock_access_init(acc, store);
}

/* ---- 序列化 ---- */

static uint32_t ap_str(char *b, uint32_t cap, uint32_t pos, const char *s)
{
    while ((s != NULL) && (*s != '\0'))
    {
        if ((pos + 1u) < cap) { b[pos] = *s; }
        pos++;
        s++;
    }
    return pos;
}

static void hex_to_str(const uint8_t *d, uint32_t n, char *out)
{
    static const char hx[] = "0123456789ABCDEF";
    uint32_t i;

    for (i = 0u; i < n; i++)
    {
        out[2u * i] = hx[(d[i] >> 4) & 0x0Fu];
        out[2u * i + 1u] = hx[d[i] & 0x0Fu];
    }
    out[2u * n] = '\0';
}

lock_access_rc_t lock_access_serialize(const lock_access_t *acc, char *buf,
                                       uint32_t cap, uint32_t *out_len)
{
    uint32_t p = 0u;
    uint16_t i;
    char tmp[256];
    char hex[LOCK_ACCESS_VERIFIER_BYTES * 2u + 1u];
    int n;
    uint8_t plen;

    if ((acc == NULL) || (buf == NULL) || (cap == 0u)) { return LOCK_ACCESS_ERR_ARG; }
    plen = (acc->pin_len == 0u) ? (uint8_t)LOCK_PIN_DEFAULT_LEN : acc->pin_len;
    if ((plen < (uint8_t)LOCK_PIN_MIN_LEN) || (plen > (uint8_t)LOCK_PIN_MAX_LEN))
    {
        return LOCK_ACCESS_ERR_FORMAT;
    }

    p = ap_str(buf, cap, p, "LA2\n");
    n = snprintf(tmp, sizeof(tmp), "NU %lu\n", (unsigned long)acc->next_user_id);
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    n = snprintf(tmp, sizeof(tmp), "EC %llu\n", (unsigned long long)acc->event_cursor);
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    n = snprintf(tmp, sizeof(tmp), "EL %llu %llu\n",
                 (unsigned long long)acc->event_last_id,
                 (unsigned long long)acc->event_evicted_through);
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    hex_to_str(acc->pin_salt, LOCK_ACCESS_PIN_SALT_LEN, hex);
    n = snprintf(tmp, sizeof(tmp), "PS %s\n", hex);
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    hex_to_str(acc->pin_digest, LOCK_ACCESS_PIN_DIGEST_LEN, hex);
    n = snprintf(tmp, sizeof(tmp), "PD %s\n", hex);
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    n = snprintf(tmp, sizeof(tmp), "PSET %u\nPB %lu\nPK %u\nPL %u\n",
                 (unsigned)acc->pin_set, (unsigned long)acc->pin_bound_user,
                 (unsigned)acc->peek_enabled, (unsigned)plen);
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    /* 管理员摘要（独立于普通 PIN；ASET=0 表示未持久化，回退编译期配对配置）。
     * 固定写出 4 行，使新快照始终携带摘要；旧固件不识别这些行 → 判格式错误 fail-closed，防止降级回默认口令。 */
    hex_to_str(acc->admin_salt, LOCK_ACCESS_ADMIN_SALT_LEN, hex);
    n = snprintf(tmp, sizeof(tmp), "AS %s\n", hex);
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    hex_to_str(acc->admin_hash, LOCK_ACCESS_ADMIN_HASH_LEN, hex);
    n = snprintf(tmp, sizeof(tmp), "AH %s\n", hex);
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    n = snprintf(tmp, sizeof(tmp), "AI %lu\nASET %u\n",
                 (unsigned long)acc->admin_iter, (unsigned)((acc->admin_set != 0u) ? 1u : 0u));
    if (n > 0) { p = ap_str(buf, cap, p, tmp); }

    for (i = 0u; i < acc->used_count; i++)
    {
        n = snprintf(tmp, sizeof(tmp), "USED %lu\n", (unsigned long)acc->used_ids[i]);
        if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    }
    for (i = 0u; i < acc->person_count; i++)
    {
        const lock_access_person_t *per = &acc->persons[i];
        n = snprintf(tmp, sizeof(tmp), "P %lu %u %s\n",
                     (unsigned long)per->user_id, (unsigned)per->status, per->name);
        if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    }
    for (i = 0u; i < acc->card_count; i++)
    {
        const lock_access_card_t *c = &acc->cards[i];
        hex_to_str(c->uid, c->uid_len, hex);
        n = snprintf(tmp, sizeof(tmp), "C %s %lu\n", hex, (unsigned long)c->user_id);
        if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    }
    for (i = 0u; i < acc->fp_count; i++)
    {
        n = snprintf(tmp, sizeof(tmp), "F %u %lu\n",
                     (unsigned)acc->fps[i].page, (unsigned long)acc->fps[i].user_id);
        if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    }
    for (i = 0u; i < acc->policy_count; i++)
    {
        const lock_access_temp_record_t *t = &acc->policy[i];
        uint8_t tlen = (t->pin_len == 0u) ? (uint8_t)LOCK_PIN_DEFAULT_LEN : t->pin_len;

        if ((tlen < (uint8_t)LOCK_PIN_MIN_LEN) || (tlen > (uint8_t)LOCK_PIN_MAX_LEN))
        {
            return LOCK_ACCESS_ERR_FORMAT;
        }
        hex_to_str(t->verifier, LOCK_ACCESS_VERIFIER_BYTES, hex);
        n = snprintf(tmp, sizeof(tmp), "TR %s %lu %u %u %u %s\n", t->ref,
                     (unsigned long)t->expire_sec, (unsigned)t->max_uses,
                     (unsigned)t->left, (unsigned)tlen, hex);
        if (n > 0) { p = ap_str(buf, cap, p, tmp); }
    }

    if (p >= cap) { return LOCK_ACCESS_ERR_ARG; }
    buf[p] = '\0';
    if (out_len != NULL) { *out_len = p; }
    return LOCK_ACCESS_OK;
}

/* ---- 反序列化（严格校验，解析成功后再替换）---- */

static void parse_hex_bytes(const char *s, uint8_t *out, uint32_t maxn)
{
    uint32_t k = 0u;

    while ((*s != '\0') && (*s != ' ') && (*s != '\r') && (*s != '\n') && (k < maxn))
    {
        int hi = hex_nib(s[0]);
        int lo = (s[1] != '\0') ? hex_nib(s[1]) : -1;
        if ((hi < 0) || (lo < 0)) { break; }
        out[k++] = (uint8_t)((hi << 4) | lo);
        s += 2;
    }
}

static uint32_t parse_u32_field(const char **pp)
{
    uint32_t v = 0u;
    const char *s = *pp;

    while (*s == ' ') { s++; }
    while ((*s >= '0') && (*s <= '9')) { v = (v * 10u) + (uint32_t)(*s - '0'); s++; }
    *pp = s;
    return v;
}

static uint64_t parse_u64_field(const char **pp)
{
    uint64_t v = 0u;
    const char *s = *pp;

    while (*s == ' ') { s++; }
    while ((*s >= '0') && (*s <= '9')) { v = (v * 10u) + (uint64_t)(*s - '0'); s++; }
    *pp = s;
    return v;
}

static void copy_name(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);

    while ((n > 0u) && ((src[n - 1u] == ' ') || (src[n - 1u] == '\r'))) { n--; }
    if (n >= cap) { n = cap - 1u; }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* 解析上下文：acc==NULL 时只做校验遍（不写目标表），否则同时写入。
 * 两遍共用同一 parse_line 解码规则；校验遍通过后装载遍不会再出现新的失败条件。 */
typedef struct
{
    lock_access_t *acc;
    uint16_t person_count;
    uint16_t card_count;
    uint16_t fp_count;
    uint16_t policy_count;
    uint8_t pin_len;
} parse_ctx_t;

/* 返回 0=成功，-1=记录非法（格式错误）。legacy=1 表示读取旧 LA1（PIN 与临时码仅六位）。 */
static int parse_line(parse_ctx_t *ctx, const char *line, int legacy)
{
    lock_access_t *acc = ctx->acc;
    const char *q;

    if (strncmp(line, "NU ", 3u) == 0) { q = line + 3; if (acc != NULL) { acc->next_user_id = parse_u32_field(&q); } return 0; }
    if (strncmp(line, "EC ", 3u) == 0) { q = line + 3; if (acc != NULL) { acc->event_cursor = parse_u64_field(&q); } return 0; }
    if (strncmp(line, "EL ", 3u) == 0)
    {
        uint64_t last_id;
        uint64_t evicted;
        q = line + 3;
        last_id = parse_u64_field(&q);
        evicted = parse_u64_field(&q);
        if ((last_id > 9007199254740991ULL) || (evicted > last_id)) { return -1; }
        if (acc != NULL)
        {
            acc->event_last_id = last_id;
            acc->event_evicted_through = evicted;
        }
        return 0;
    }
    if (strncmp(line, "PS ", 3u) == 0)
    {
        if (acc != NULL) { parse_hex_bytes(line + 3, acc->pin_salt, LOCK_ACCESS_PIN_SALT_LEN); }
        return 0;
    }
    if (strncmp(line, "PD ", 3u) == 0)
    {
        if (acc != NULL) { parse_hex_bytes(line + 3, acc->pin_digest, LOCK_ACCESS_PIN_DIGEST_LEN); }
        return 0;
    }
    if (strncmp(line, "PSET ", 5u) == 0)
    {
        q = line + 5;
        if (acc != NULL) { acc->pin_set = (uint8_t)((parse_u32_field(&q) != 0u) ? 1u : 0u); }
        return 0;
    }
    if (strncmp(line, "PB ", 3u) == 0) { q = line + 3; if (acc != NULL) { acc->pin_bound_user = parse_u32_field(&q); } return 0; }
    if (strncmp(line, "PK ", 3u) == 0)
    {
        q = line + 3;
        if (acc != NULL) { acc->peek_enabled = (uint8_t)((parse_u32_field(&q) != 0u) ? 1u : 0u); }
        return 0;
    }
    if (strncmp(line, "PL ", 3u) == 0)
    {
        uint32_t plen;
        if (legacy != 0) { return -1; } /* 旧 LA1 不应出现 PL 行 */
        q = line + 3;
        plen = parse_u32_field(&q);
        if ((plen < (uint32_t)LOCK_PIN_MIN_LEN) || (plen > (uint32_t)LOCK_PIN_MAX_LEN))
        {
            return -1;
        }
        ctx->pin_len = (uint8_t)plen;
        if (acc != NULL) { acc->pin_len = (uint8_t)plen; }
        return 0;
    }
    /* 管理员摘要（LA2 起可选；旧快照无这些行 → admin_set 保持 0，回退编译期默认）。 */
    if (strncmp(line, "ASET ", 5u) == 0)
    {
        q = line + 5;
        if (acc != NULL) { acc->admin_set = (uint8_t)((parse_u32_field(&q) != 0u) ? 1u : 0u); }
        return 0;
    }
    if (strncmp(line, "AS ", 3u) == 0)
    {
        if (acc != NULL) { parse_hex_bytes(line + 3, acc->admin_salt, LOCK_ACCESS_ADMIN_SALT_LEN); }
        return 0;
    }
    if (strncmp(line, "AH ", 3u) == 0)
    {
        if (acc != NULL) { parse_hex_bytes(line + 3, acc->admin_hash, LOCK_ACCESS_ADMIN_HASH_LEN); }
        return 0;
    }
    if (strncmp(line, "AI ", 3u) == 0)
    {
        q = line + 3;
        if (acc != NULL) { acc->admin_iter = parse_u32_field(&q); }
        return 0;
    }

    if (strncmp(line, "USED ", 5u) == 0)
    {
        uint32_t id;
        q = line + 5;
        id = parse_u32_field(&q);
        if (id == 0u) { return -1; }
        if (acc != NULL) { (void)used_add(acc, id); } /* 超容量则忽略（历史仅用于去重） */
        return 0;
    }
    if (strncmp(line, "P ", 2u) == 0)
    {
        uint32_t user_id;
        uint32_t status;
        q = line + 2;
        user_id = parse_u32_field(&q);
        status = parse_u32_field(&q);
        while (*q == ' ') { q++; }
        if ((user_id == 0u) || (status > (uint32_t)LOCK_ACCESS_PERSON_DISABLED)) { return -1; }
        if (!name_valid(q)) { return -1; }
        if (ctx->person_count >= (uint16_t)LOCK_ACCESS_MAX_PERSONS) { return -1; }
        if (acc != NULL)
        {
            lock_access_person_t *per = &acc->persons[ctx->person_count];
            memset(per, 0, sizeof(*per));
            per->user_id = user_id;
            per->status = (uint8_t)status;
            copy_name(per->name, sizeof(per->name), q);
        }
        ctx->person_count++;
        if (acc != NULL) { acc->person_count = ctx->person_count; }
        return 0;
    }
    if (strncmp(line, "C ", 2u) == 0)
    {
        uint8_t uid[LOCK_ACCESS_UID_MAX];
        uint32_t user_id;
        uint8_t ul = 0u;
        const char *r;
        memset(uid, 0, sizeof(uid));
        r = line + 2;
        while ((*r != '\0') && (*r != ' ')) { r++; }
        ul = (uint8_t)((r - (line + 2)) / 2);
        if (!uid_len_valid(ul)) { return -1; }
        parse_hex_bytes(line + 2, uid, LOCK_ACCESS_UID_MAX);
        q = r;
        user_id = parse_u32_field(&q);
        if (ctx->card_count >= (uint16_t)LOCK_ACCESS_MAX_CARDS) { return -1; }
        if (acc != NULL) { (void)card_insert(acc, uid, ul, user_id); }
        ctx->card_count++;
        if (acc != NULL) { acc->card_count = ctx->card_count; }
        return 0;
    }
    if (strncmp(line, "F ", 2u) == 0)
    {
        uint32_t page;
        uint32_t user_id;
        q = line + 2;
        page = parse_u32_field(&q);
        user_id = parse_u32_field(&q);
        if (page > 999u) { return -1; }
        if (ctx->fp_count >= (uint16_t)LOCK_ACCESS_MAX_FPS) { return -1; }
        if (acc != NULL) { (void)fp_insert(acc, (uint16_t)page, user_id); }
        ctx->fp_count++;
        if (acc != NULL) { acc->fp_count = ctx->fp_count; }
        return 0;
    }
    if (strncmp(line, "TR ", 3u) == 0)
    {
        char ref[LOCK_ACCESS_TEMP_REF_LEN + 1u];
        uint32_t k = 0u;
        uint32_t expire;
        uint32_t maxu;
        uint32_t left;
        uint32_t plen;
        lock_access_temp_record_t rec;
        q = line + 3;
        while ((*q != '\0') && (*q != ' ') && (k < (uint32_t)LOCK_ACCESS_TEMP_REF_LEN)) { ref[k++] = *q++; }
        ref[k] = '\0';
        expire = parse_u32_field(&q);
        maxu = parse_u32_field(&q);
        left = parse_u32_field(&q);
        if (legacy != 0)
        {
            plen = (uint32_t)LOCK_PIN_DEFAULT_LEN;
        }
        else
        {
            plen = parse_u32_field(&q);
            if ((plen < (uint32_t)LOCK_PIN_MIN_LEN) || (plen > (uint32_t)LOCK_PIN_MAX_LEN))
            {
                return -1;
            }
        }
        if ((k == 0u) || (maxu > 255u) || (left > 255u)) { return -1; }
        memset(&rec, 0, sizeof(rec));
        memcpy(rec.ref, ref, k + 1u);
        rec.expire_sec = expire;
        rec.max_uses = (uint8_t)maxu;
        rec.left = (uint8_t)left;
        rec.pin_len = (uint8_t)plen;
        while (*q == ' ') { q++; }
        parse_hex_bytes(q, rec.verifier, LOCK_ACCESS_VERIFIER_BYTES);
        if (!temp_record_valid(&rec)) { return -1; } /* 与 03 校验一致 */
        if (ctx->policy_count >= (uint16_t)LOCK_ACCESS_MAX_TEMPS) { return -1; }
        if (acc != NULL) { acc->policy[ctx->policy_count] = rec; }
        ctx->policy_count++;
        if (acc != NULL) { acc->policy_count = ctx->policy_count; }
        return 0;
    }
    return -1; /* 未知记录 = 格式错误（严格） */
}

/* 扫描一遍快照文本：acc==NULL 为校验遍（不写表），acc!=NULL 为装载遍。
 * 返回 0=通过，-1=格式/字段/容量/截断错误。 */
static int scan_snapshot(lock_access_t *acc, const char *buf, uint32_t len,
                         int *out_legacy, uint8_t *out_pin_len)
{
    parse_ctx_t ctx;
    const char *p;
    const char *end;
    char line[256];
    int first = 1;
    int legacy = 0;
    int seen_nu = 0;
    int seen_pl = 0;

    memset(&ctx, 0, sizeof(ctx));
    ctx.acc = acc;

    p = buf;
    end = buf + len;
    while (p < end)
    {
        uint32_t li = 0u;

        while ((p < end) && (*p != '\n'))
        {
            if ((li + 1u) < (uint32_t)sizeof(line)) { line[li] = *p; }
            li++;
            p++;
        }
        if (p < end) { p++; }
        if (li >= (uint32_t)sizeof(line)) { li = (uint32_t)sizeof(line) - 1u; }
        line[li] = '\0';
        if ((li > 0u) && (line[li - 1u] == '\r')) { line[li - 1u] = '\0'; }
        if (line[0] == '\0') { continue; }

        if (first != 0)
        {
            if (strcmp(line, "LA1") == 0)
            {
                legacy = 1;
                ctx.pin_len = (uint8_t)LOCK_PIN_DEFAULT_LEN;
                if (acc != NULL) { acc->pin_len = (uint8_t)LOCK_PIN_DEFAULT_LEN; }
            }
            else if (strcmp(line, "LA2") == 0)
            {
                legacy = 0;
            }
            else
            {
                return -1; /* 版本不符 */
            }
            first = 0;
            continue;
        }
        if (strncmp(line, "NU ", 3u) == 0) { seen_nu = 1; }
        if (strncmp(line, "PL ", 3u) == 0) { seen_pl = 1; }
        if (parse_line(&ctx, line, legacy) != 0) { return -1; }
    }

    if (first != 0) { return -1; } /* 空/无版本行 */
    /* 仅版本行（无 NU 结构行）= 截断快照须拒绝；合法空凭据清单含 NU 行才算有效。
     * LA2 必须显式含 PL 行；LA1 旧快照一律按六位解释。 */
    if (seen_nu == 0) { return -1; }
    if ((legacy == 0) && (seen_pl == 0)) { return -1; }
    if ((ctx.pin_len < (uint8_t)LOCK_PIN_MIN_LEN) ||
        (ctx.pin_len > (uint8_t)LOCK_PIN_MAX_LEN))
    {
        return -1;
    }
    *out_legacy = legacy;
    *out_pin_len = ctx.pin_len;
    return 0;
}

lock_access_rc_t lock_access_deserialize(lock_access_t *acc, const char *buf, uint32_t len)
{
    const lock_access_store_t *store;
    uint8_t persistent;
    int legacy = 0;
    uint8_t pin_len = 0u;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (buf == NULL) { return LOCK_ACCESS_ERR_FORMAT; } /* 空/无版本行 */
    store = acc->store;
    persistent = acc->persistent;

    /* 第一遍：只校验，不触碰旧表；任何格式错误在此返回，旧表保持不变。 */
    if (scan_snapshot(NULL, buf, len, &legacy, &pin_len) != 0)
    {
        return LOCK_ACCESS_ERR_FORMAT;
    }

    /* 第二遍：同一解码规则直接装载到已清空的目标表（校验已覆盖全部失败条件）。 */
    acc_reset(acc);
    acc->persistent = persistent;
    if (scan_snapshot(acc, buf, len, &legacy, &pin_len) != 0)
    {
        /* 防御路径：理论不可达；即使触发也不保留半张表。 */
        acc_reset(acc);
        acc->persistent = persistent;
        acc->store = store;
        return LOCK_ACCESS_ERR_FORMAT;
    }

    /* 解析成功：替换 acc，保留 store 与调用方的 admin 状态（重置为 0）。 */
    acc->store = store;
    acc->persistent = persistent;
    acc->admin_online = 0u;
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_flush(lock_access_t *acc)
{
    uint32_t len = 0u;
    lock_access_rc_t rc;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (acc->persistent == 0u) { return LOCK_ACCESS_OK; } /* 显式内存演示：无后端即视为成功 */
    if ((acc->store == NULL) || (acc->store->write == NULL)) { return LOCK_ACCESS_ERR_STORE; } /* 持久模式后端缺失：不假成功 */
    rc = lock_access_serialize(acc, s_iobuf, (uint32_t)sizeof(s_iobuf), &len);
    if (rc != LOCK_ACCESS_OK) { return LOCK_ACCESS_ERR_STORE; }
    if (acc->store->write(acc->store->ctx, s_iobuf, len) != 0) { return LOCK_ACCESS_ERR_STORE; }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_save(const lock_access_t *acc)
{
    return lock_access_flush((lock_access_t *)acc); /* flush 只读 acc，仅写 store */
}

int lock_access_persistent_mode(const lock_access_t *acc)
{
    return (acc != NULL) && (acc->persistent != 0u);
}

/* ------------------------------------------------------------------ */
/* 管理登录态                                                          */
/* ------------------------------------------------------------------ */

void lock_access_admin_set_online(lock_access_t *acc, int online)
{
    if (acc != NULL) { acc->admin_online = (uint8_t)((online != 0) ? 1u : 0u); }
}

int lock_access_admin_is_online(const lock_access_t *acc)
{
    return (acc != NULL) && (acc->admin_online != 0u);
}

lock_access_rc_t lock_access_admin_cred_get(const lock_access_t *acc,
    uint8_t salt[LOCK_ACCESS_ADMIN_SALT_LEN], uint8_t *salt_len,
    uint8_t hash[LOCK_ACCESS_ADMIN_HASH_LEN], uint8_t *hash_len,
    uint32_t *iterations, int *is_set)
{
    if (acc == NULL)
    {
        return LOCK_ACCESS_ERR_ARG;
    }
    if (acc->admin_set == 0u)
    {
        if (is_set != NULL) { *is_set = 0; }
        return LOCK_ACCESS_OK; /* 未持久化：不改写输出，由上层回退编译期默认 */
    }
    if (salt != NULL) { memcpy(salt, acc->admin_salt, LOCK_ACCESS_ADMIN_SALT_LEN); }
    if (salt_len != NULL) { *salt_len = (uint8_t)LOCK_ACCESS_ADMIN_SALT_LEN; }
    if (hash != NULL) { memcpy(hash, acc->admin_hash, LOCK_ACCESS_ADMIN_HASH_LEN); }
    if (hash_len != NULL) { *hash_len = (uint8_t)LOCK_ACCESS_ADMIN_HASH_LEN; }
    if (iterations != NULL) { *iterations = acc->admin_iter; }
    if (is_set != NULL) { *is_set = 1; }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_admin_cred_set(lock_access_t *acc,
    const uint8_t *salt, uint8_t salt_len,
    const uint8_t *hash, uint8_t hash_len, uint32_t iterations)
{
    if ((acc == NULL) || (salt == NULL) || (hash == NULL))
    {
        return LOCK_ACCESS_ERR_ARG;
    }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if ((salt_len != (uint8_t)LOCK_ACCESS_ADMIN_SALT_LEN) ||
        (hash_len != (uint8_t)LOCK_ACCESS_ADMIN_HASH_LEN) ||
        (iterations == 0u) || (iterations > 1000000u))
    {
        return LOCK_ACCESS_ERR_ARG;
    }
    memcpy(acc->admin_salt, salt, LOCK_ACCESS_ADMIN_SALT_LEN);
    memcpy(acc->admin_hash, hash, LOCK_ACCESS_ADMIN_HASH_LEN);
    acc->admin_iter = iterations;
    acc->admin_set = 1u;
    return LOCK_ACCESS_OK;
}

/* ------------------------------------------------------------------ */
/* 人员管理                                                            */
/* ------------------------------------------------------------------ */

int lock_access_user_exists(const lock_access_t *acc, uint32_t user_id)
{
    int idx = (acc != NULL) ? person_index(acc, user_id) : -1;

    if (idx < 0) { return 0; }
    return (acc->persons[idx].status == (uint8_t)LOCK_ACCESS_PERSON_ACTIVE) ? 1 : 0;
}

const lock_access_person_t *lock_access_user_find(const lock_access_t *acc, uint32_t user_id)
{
    int idx = (acc != NULL) ? person_index(acc, user_id) : -1;

    return (idx >= 0) ? &acc->persons[idx] : NULL;
}

uint16_t lock_access_user_count(const lock_access_t *acc)
{
    return (acc != NULL) ? acc->person_count : 0u;
}

const lock_access_person_t *lock_access_user_at(const lock_access_t *acc, uint16_t index)
{
    if ((acc == NULL) || (index >= acc->person_count)) { return NULL; }
    return &acc->persons[index];
}

lock_access_rc_t lock_access_user_name(const lock_access_t *acc, uint32_t user_id,
                                       char *buf, uint8_t cap)
{
    const lock_access_person_t *per;

    if ((acc == NULL) || (buf == NULL) || (cap == 0u)) { return LOCK_ACCESS_ERR_ARG; }
    per = lock_access_user_find(acc, user_id);
    if (per == NULL) { return LOCK_ACCESS_ERR_NOTFOUND; }
    (void)snprintf(buf, (size_t)cap, "%s", per->name);
    return LOCK_ACCESS_OK;
}

static lock_access_rc_t user_create(lock_access_t *acc, uint32_t user_id, const char *name)
{
    lock_access_person_t *per;

    if (acc->person_count >= (uint16_t)LOCK_ACCESS_MAX_PERSONS) { return LOCK_ACCESS_ERR_FULL; }
    /* used_ids 满时不得丢弃旧编号后继续发号：容量不足直接拒绝新增。 */
    if (!used_contains(acc, user_id) &&
        (acc->used_count >= (uint16_t)LOCK_ACCESS_MAX_USED_IDS))
    {
        return LOCK_ACCESS_ERR_FULL;
    }
    per = &acc->persons[acc->person_count];
    memset(per, 0, sizeof(*per));
    per->user_id = user_id;
    per->status = (uint8_t)LOCK_ACCESS_PERSON_ACTIVE;
    (void)snprintf(per->name, sizeof(per->name), "%s", name);
    acc->person_count++;
    (void)used_add(acc, user_id);
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_user_add(lock_access_t *acc, const char *name, uint32_t *out_user_id)
{
    uint32_t id;

    if ((acc == NULL) || (name == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (!name_valid(name)) { return LOCK_ACCESS_ERR_ARG; }
    if (acc->person_count >= (uint16_t)LOCK_ACCESS_MAX_PERSONS) { return LOCK_ACCESS_ERR_FULL; }

    id = acc->next_user_id;
    if (id == 0u) { return LOCK_ACCESS_ERR_FULL; }
    while ((used_contains(acc, id) != 0) || (person_index(acc, id) >= 0))
    {
        id++;
        if (id == 0u) { return LOCK_ACCESS_ERR_FULL; }
    }
    if (user_create(acc, id, name) != LOCK_ACCESS_OK) { return LOCK_ACCESS_ERR_FULL; }
    acc->next_user_id = (id == 0xFFFFFFFFu) ? 0u : (id + 1u);
    if (out_user_id != NULL) { *out_user_id = id; }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_user_add_with_id(lock_access_t *acc, uint32_t user_id,
                                              const char *name)
{
    if ((acc == NULL) || (name == NULL) || (user_id == 0u)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (!name_valid(name)) { return LOCK_ACCESS_ERR_ARG; }
    if (used_contains(acc, user_id) || (person_index(acc, user_id) >= 0))
    {
        return LOCK_ACCESS_ERR_CONFLICT; /* 编号不可复用 */
    }
    if (user_create(acc, user_id, name) != LOCK_ACCESS_OK) { return LOCK_ACCESS_ERR_FULL; }
    if (user_id >= acc->next_user_id)
    {
        acc->next_user_id = (user_id == 0xFFFFFFFFu) ? 0u : (user_id + 1u);
    }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_user_delete(lock_access_t *acc, uint32_t user_id)
{
    int idx;
    uint16_t i;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    idx = person_index(acc, user_id);
    if (idx < 0) { return LOCK_ACCESS_ERR_NOTFOUND; }
    if (acc->persons[idx].status == (uint8_t)LOCK_ACCESS_PERSON_DISABLED)
    {
        return LOCK_ACCESS_ERR_CONFLICT; /* 停用人员禁止 DEL：避免把被禁凭据解绑成可用 */
    }
    if (acc->persons[idx].status != (uint8_t)LOCK_ACCESS_PERSON_ACTIVE)
    {
        return LOCK_ACCESS_ERR_NOTFOUND; /* 已删除/非法状态不可作为有效人员删除 */
    }

    /* 仅解绑：卡/指纹/PIN 归属清空、本体保留。 */
    for (i = 0u; i < acc->card_count; i++)
    {
        if (acc->cards[i].user_id == user_id) { acc->cards[i].user_id = 0u; }
    }
    for (i = 0u; i < acc->fp_count; i++)
    {
        if (acc->fps[i].user_id == user_id) { acc->fps[i].user_id = 0u; }
    }
    if (acc->pin_bound_user == user_id) { acc->pin_bound_user = 0u; }

    /* 回收槽位；编号仍保留在 used_ids（不可复用）。 */
    person_remove_at(acc, (uint16_t)idx);
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_user_del(lock_access_t *acc, uint32_t user_id)
{
    return lock_access_user_delete(acc, user_id);
}

lock_access_rc_t lock_access_user_rename(lock_access_t *acc, uint32_t user_id, const char *name)
{
    int idx;

    if ((acc == NULL) || (name == NULL) || (user_id == 0u)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (!name_valid(name)) { return LOCK_ACCESS_ERR_ARG; }
    idx = person_index(acc, user_id);
    if ((idx < 0) ||
        (acc->persons[idx].status == (uint8_t)LOCK_ACCESS_PERSON_DELETED))
    {
        return LOCK_ACCESS_ERR_NOTFOUND;
    }
    (void)snprintf(acc->persons[idx].name, sizeof(acc->persons[idx].name), "%s", name);
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_user_set_enabled(lock_access_t *acc, uint32_t user_id, int enabled)
{
    int idx;
    uint8_t want;

    if ((acc == NULL) || (user_id == 0u)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    idx = person_index(acc, user_id);
    if ((idx < 0) ||
        (acc->persons[idx].status == (uint8_t)LOCK_ACCESS_PERSON_DELETED))
    {
        return LOCK_ACCESS_ERR_NOTFOUND;
    }
    if (acc->persons[idx].status > (uint8_t)LOCK_ACCESS_PERSON_DISABLED)
    {
        return LOCK_ACCESS_ERR_NOTFOUND;
    }
    want = (uint8_t)((enabled != 0) ? LOCK_ACCESS_PERSON_ACTIVE : LOCK_ACCESS_PERSON_DISABLED);
    acc->persons[idx].status = want;
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_user_revoke(lock_access_t *acc, uint32_t user_id,
                                         uint16_t *out_removed, int *out_pin_needs_reset)
{
    int idx;
    uint16_t removed = 0u;
    uint16_t i;
    int pin_reset = 0;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    idx = person_index(acc, user_id);
    if (idx < 0)
    {
        if (out_removed != NULL) { *out_removed = 0u; }
        if (out_pin_needs_reset != NULL) { *out_pin_needs_reset = 0; }
        return LOCK_ACCESS_ERR_NOTFOUND;
    }

    i = 0u;
    while (i < acc->card_count)
    {
        if (acc->cards[i].user_id == user_id) { card_remove_at(acc, i); removed++; }
        else { i++; }
    }
    i = 0u;
    while (i < acc->fp_count)
    {
        if (acc->fps[i].user_id == user_id) { fp_remove_at(acc, i); removed++; }
        else { i++; }
    }
    if ((acc->pin_set != 0u) && (acc->pin_bound_user == user_id)) { pin_reset = 1; }

    if (out_removed != NULL) { *out_removed = removed; }
    if (out_pin_needs_reset != NULL) { *out_pin_needs_reset = pin_reset; }
    return (pin_reset != 0) ? LOCK_ACCESS_ERR_STATE : LOCK_ACCESS_OK;
}

/* ------------------------------------------------------------------ */
/* 卡片凭据                                                            */
/* ------------------------------------------------------------------ */

lock_access_rc_t lock_access_card_add(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len,
                                      uint32_t user_id)
{
    lock_access_rc_t trc;

    if ((acc == NULL) || (uid == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (!uid_len_valid(uid_len)) { return LOCK_ACCESS_ERR_ARG; }
    if (card_index(acc, uid, uid_len) >= 0) { return LOCK_ACCESS_ERR_CONFLICT; }
    trc = bind_target_check(acc, user_id);
    if (trc != LOCK_ACCESS_OK) { return trc; }
    if (card_insert(acc, uid, uid_len, user_id) != 0) { return LOCK_ACCESS_ERR_FULL; }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_card_bind(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len,
                                       uint32_t user_id)
{
    int idx;
    lock_access_rc_t trc;

    if ((acc == NULL) || (uid == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (!uid_len_valid(uid_len)) { return LOCK_ACCESS_ERR_ARG; }
    idx = card_index(acc, uid, uid_len);
    if (idx < 0) { return LOCK_ACCESS_ERR_CARD_NF; }
    if (owner_is_disabled(acc, acc->cards[idx].user_id)) { return LOCK_ACCESS_ERR_CONFLICT; }
    trc = bind_target_check(acc, user_id);
    if (trc != LOCK_ACCESS_OK) { return trc; }
    acc->cards[idx].user_id = user_id;
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_card_remove(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len)
{
    int idx;

    if ((acc == NULL) || (uid == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    idx = card_index(acc, uid, uid_len);
    if (idx < 0) { return LOCK_ACCESS_ERR_NOTFOUND; }
    card_remove_at(acc, (uint16_t)idx);
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_card_clear(lock_access_t *acc)
{
    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    memset(acc->cards, 0, sizeof(acc->cards));
    acc->card_count = 0u;
    return LOCK_ACCESS_OK;
}

int lock_access_card_lookup(const lock_access_t *acc, const uint8_t *uid, uint8_t uid_len,
                            uint32_t *out_user_id)
{
    int idx = (acc != NULL) ? card_index(acc, uid, uid_len) : -1;

    if (idx < 0) { return 0; }
    if (out_user_id != NULL) { *out_user_id = acc->cards[idx].user_id; }
    return 1;
}

int lock_access_card_authorize(const lock_access_t *acc, const uint8_t *uid, uint8_t uid_len)
{
    int idx;

    if (acc == NULL) { return 0; }
    idx = card_index(acc, uid, uid_len);
    if (idx < 0) { return 0; }
    /* 绑定人员必须存在且为启用状态；未绑定（user_id=0）的合法存量卡保持原能力。 */
    return person_authorized(acc, acc->cards[idx].user_id);
}

uint16_t lock_access_card_count(const lock_access_t *acc)
{
    return (acc != NULL) ? acc->card_count : 0u;
}

const lock_access_card_t *lock_access_card_at(const lock_access_t *acc, uint16_t index)
{
    if ((acc == NULL) || (index >= acc->card_count)) { return NULL; }
    return &acc->cards[index];
}

lock_access_rc_t lock_access_bind_card(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len,
                                       uint32_t user_id)
{
    int idx;
    lock_access_rc_t trc;

    if ((acc == NULL) || (uid == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (!uid_len_valid(uid_len)) { return LOCK_ACCESS_ERR_ARG; }
    idx = card_index(acc, uid, uid_len);
    if (idx >= 0)
    {
        if (owner_is_disabled(acc, acc->cards[idx].user_id)) { return LOCK_ACCESS_ERR_CONFLICT; }
        trc = bind_target_check(acc, user_id);
        if (trc != LOCK_ACCESS_OK) { return trc; }
        acc->cards[idx].user_id = user_id;
        return LOCK_ACCESS_OK;
    }
    trc = bind_target_check(acc, user_id);
    if (trc != LOCK_ACCESS_OK) { return trc; }
    if (card_insert(acc, uid, uid_len, user_id) != 0) { return LOCK_ACCESS_ERR_FULL; }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_unbind_card(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len)
{
    return lock_access_card_remove(acc, uid, uid_len);
}

lock_access_rc_t lock_access_user_by_card(const lock_access_t *acc, const uint8_t *uid,
                                          uint8_t uid_len, uint32_t *out_user_id)
{
    uint32_t id = 0u;

    if (!lock_access_card_lookup(acc, uid, uid_len, &id)) { return LOCK_ACCESS_ERR_NOTFOUND; }
    if (out_user_id != NULL) { *out_user_id = id; }
    return LOCK_ACCESS_OK;
}

/* ------------------------------------------------------------------ */
/* 指纹页号凭据                                                        */
/* ------------------------------------------------------------------ */

lock_access_rc_t lock_access_fp_add(lock_access_t *acc, uint16_t page, uint32_t user_id)
{
    lock_access_rc_t trc;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (page > 999u) { return LOCK_ACCESS_ERR_ARG; }
    if (fp_index(acc, page) >= 0) { return LOCK_ACCESS_ERR_CONFLICT; }
    trc = bind_target_check(acc, user_id);
    if (trc != LOCK_ACCESS_OK) { return trc; }
    if (fp_insert(acc, page, user_id) != 0) { return LOCK_ACCESS_ERR_FULL; }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_fp_bind(lock_access_t *acc, uint16_t page, uint32_t user_id)
{
    int idx;
    lock_access_rc_t trc;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (page > 999u) { return LOCK_ACCESS_ERR_ARG; }
    idx = fp_index(acc, page);
    if (idx < 0) { return LOCK_ACCESS_ERR_FP_NF; }
    if (owner_is_disabled(acc, acc->fps[idx].user_id)) { return LOCK_ACCESS_ERR_CONFLICT; }
    trc = bind_target_check(acc, user_id);
    if (trc != LOCK_ACCESS_OK) { return trc; }
    acc->fps[idx].user_id = user_id;
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_fp_remove(lock_access_t *acc, uint16_t page)
{
    int idx;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    idx = fp_index(acc, page);
    if (idx < 0) { return LOCK_ACCESS_ERR_NOTFOUND; }
    fp_remove_at(acc, (uint16_t)idx);
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_fp_clear(lock_access_t *acc)
{
    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    memset(acc->fps, 0, sizeof(acc->fps));
    acc->fp_count = 0u;
    return LOCK_ACCESS_OK;
}

int lock_access_fp_lookup(const lock_access_t *acc, uint16_t page, uint32_t *out_user_id)
{
    int idx = (acc != NULL) ? fp_index(acc, page) : -1;

    if (idx < 0) { return 0; }
    if (out_user_id != NULL) { *out_user_id = acc->fps[idx].user_id; }
    return 1;
}

uint16_t lock_access_fp_count(const lock_access_t *acc)
{
    return (acc != NULL) ? acc->fp_count : 0u;
}

const lock_access_fp_t *lock_access_fp_at(const lock_access_t *acc, uint16_t index)
{
    if ((acc == NULL) || (index >= acc->fp_count)) { return NULL; }
    return &acc->fps[index];
}

lock_access_rc_t lock_access_bind_fp(lock_access_t *acc, uint16_t page, uint32_t user_id)
{
    int idx;
    lock_access_rc_t trc;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (page > 999u) { return LOCK_ACCESS_ERR_ARG; }
    idx = fp_index(acc, page);
    if (idx >= 0)
    {
        if (owner_is_disabled(acc, acc->fps[idx].user_id)) { return LOCK_ACCESS_ERR_CONFLICT; }
        trc = bind_target_check(acc, user_id);
        if (trc != LOCK_ACCESS_OK) { return trc; }
        acc->fps[idx].user_id = user_id;
        return LOCK_ACCESS_OK;
    }
    trc = bind_target_check(acc, user_id);
    if (trc != LOCK_ACCESS_OK) { return trc; }
    if (fp_insert(acc, page, user_id) != 0) { return LOCK_ACCESS_ERR_FULL; }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_unbind_fp(lock_access_t *acc, uint16_t page)
{
    return lock_access_fp_remove(acc, page);
}

lock_access_rc_t lock_access_user_by_fp(const lock_access_t *acc, uint16_t page, uint32_t *out_user_id)
{
    uint32_t id = 0u;

    if (!lock_access_fp_lookup(acc, page, &id)) { return LOCK_ACCESS_ERR_NOTFOUND; }
    if (out_user_id != NULL) { *out_user_id = id; }
    return LOCK_ACCESS_OK;
}

/* ------------------------------------------------------------------ */
/* 普通 PIN                                                            */
/* ------------------------------------------------------------------ */

lock_access_rc_t lock_access_pin_set(lock_access_t *acc, const uint8_t *digits, uint8_t len,
                                     uint32_t user_id)
{
    uint8_t i;
    uint8_t d[LOCK_ACCESS_PIN_DIGEST_LEN];
    static const uint8_t zero_salt[LOCK_ACCESS_PIN_SALT_LEN] = { 0u, 0u, 0u, 0u };
    lock_access_rc_t trc;

    if ((acc == NULL) || (digits == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if ((len < (uint8_t)LOCK_PIN_MIN_LEN) || (len > (uint8_t)LOCK_PIN_MAX_LEN))
    {
        return LOCK_ACCESS_ERR_ARG;
    }
    for (i = 0u; i < len; i++) { if (digits[i] > 9u) { return LOCK_ACCESS_ERR_ARG; } }
    trc = bind_target_check(acc, user_id);
    if (trc != LOCK_ACCESS_OK) { return trc; }

    /* 停用归属保护（docs/04 §3.1）：当前普通 PIN 归属为停用人员时，禁止用同码重设
     *（无论是否清除/更换归属）来恢复旧码；更换有效新码允许并按其归属规则落盘。 */
    if ((acc->pin_set != 0u) && owner_is_disabled(acc, acc->pin_bound_user))
    {
        uint8_t salt[LOCK_ACCESS_PIN_SALT_LEN];
        if (memcmp(acc->pin_salt, zero_salt, LOCK_ACCESS_PIN_SALT_LEN) == 0)
        {
            memcpy(salt, s_demo_salt, LOCK_ACCESS_PIN_SALT_LEN);
        }
        else
        {
            memcpy(salt, acc->pin_salt, LOCK_ACCESS_PIN_SALT_LEN);
        }
        lock_access_pin_digest(salt, digits, len, d);
        if ((len == acc->pin_len) &&
            (memcmp(d, acc->pin_digest, LOCK_ACCESS_PIN_DIGEST_LEN) == 0))
        {
            return LOCK_ACCESS_ERR_CONFLICT;
        }
    }

    if (memcmp(acc->pin_salt, zero_salt, LOCK_ACCESS_PIN_SALT_LEN) == 0)
    {
        memcpy(acc->pin_salt, s_demo_salt, LOCK_ACCESS_PIN_SALT_LEN);
    }
    lock_access_pin_digest(acc->pin_salt, digits, len, acc->pin_digest);
    acc->pin_len = len;
    acc->pin_set = 1u;
    acc->pin_bound_user = user_id;
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_pin_bind(lock_access_t *acc, uint32_t user_id)
{
    lock_access_rc_t trc;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (acc->pin_set == 0u) { return LOCK_ACCESS_ERR_STATE; } /* 只改既有普通 PIN 归属 */
    if (owner_is_disabled(acc, acc->pin_bound_user)) { return LOCK_ACCESS_ERR_CONFLICT; }
    trc = bind_target_check(acc, user_id);
    if (trc != LOCK_ACCESS_OK) { return trc; }
    acc->pin_bound_user = user_id;
    return LOCK_ACCESS_OK;
}

uint32_t lock_access_pin_bound_user(const lock_access_t *acc)
{
    return (acc != NULL) ? acc->pin_bound_user : 0u;
}

int lock_access_pin_is_set(const lock_access_t *acc)
{
    return (acc != NULL) && (acc->pin_set != 0u);
}

int lock_access_pin_verify(const lock_access_t *acc, const uint8_t *digits, uint8_t len,
                           uint32_t *out_user_id)
{
    uint8_t d[LOCK_ACCESS_PIN_DIGEST_LEN];

    if ((acc == NULL) || (digits == NULL)) { return 0; }
    if ((acc->pin_set == 0u) ||
        (acc->pin_len < (uint8_t)LOCK_PIN_MIN_LEN) ||
        (acc->pin_len > (uint8_t)LOCK_PIN_MAX_LEN)) { return 0; }
    if (len != acc->pin_len) { return 0; }
    lock_access_pin_digest(acc->pin_salt, digits, len, d);
    if (memcmp(d, acc->pin_digest, LOCK_ACCESS_PIN_DIGEST_LEN) != 0) { return 0; }
    if (out_user_id != NULL) { *out_user_id = acc->pin_bound_user; }
    return 1;
}

int lock_access_pin_authorize(const lock_access_t *acc, const uint8_t *digits, uint8_t len)
{
    return lock_access_pin_verify(acc, digits, len, NULL);
}

/* ------------------------------------------------------------------ */
/* 临时码策略（完整快照，与 03 对齐）                                  */
/* ------------------------------------------------------------------ */

static int policy_snapshot_valid(const lock_access_policy_snapshot_t *snap)
{
    uint8_t i;
    uint8_t j;

    if (snap == NULL) { return 0; }
    if (snap->peek_enabled > 1u) { return 0; }
    if (snap->count > (uint8_t)LOCK_ACCESS_MAX_TEMPS) { return 0; }
    for (i = 0u; i < snap->count; i++)
    {
        if (!temp_record_valid(&snap->items[i])) { return 0; } /* 与 03 校验一致 */
        for (j = 0u; j < i; j++)
        {
            if (strcmp(snap->items[i].ref, snap->items[j].ref) == 0) { return 0; }
        }
    }
    return 1;
}

lock_access_rc_t lock_access_policy_store(lock_access_t *acc,
                                          const lock_access_policy_snapshot_t *snap)
{
    uint8_t bak_count;
    uint8_t bak_peek;
    uint8_t i;

    if ((acc == NULL) || (snap == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (!policy_snapshot_valid(snap)) { return LOCK_ACCESS_ERR_ARG; }

    /* 备份旧策略以支持落盘失败回滚。改用文件级静态 s_policy_bak（避免 ~2KB 整表栈备份）。 */
    memcpy(s_policy_bak, acc->policy, sizeof(s_policy_bak));
    bak_count = (uint8_t)acc->policy_count;
    bak_peek = acc->peek_enabled;

    memset(acc->policy, 0, sizeof(acc->policy));
    for (i = 0u; i < snap->count; i++)
    {
        acc->policy[i] = snap->items[i];
    }
    acc->policy_count = (uint16_t)snap->count;
    acc->peek_enabled = (uint8_t)((snap->peek_enabled != 0u) ? 1u : 0u);

    if (lock_access_flush(acc) != LOCK_ACCESS_OK)
    {
        memcpy(acc->policy, s_policy_bak, sizeof(s_policy_bak));
        acc->policy_count = (uint16_t)bak_count;
        acc->peek_enabled = bak_peek;
        return LOCK_ACCESS_ERR_STORE;
    }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_policy_load(const lock_access_t *acc,
                                         lock_access_policy_snapshot_t *out)
{
    uint8_t i;

    if ((acc == NULL) || (out == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    memset(out, 0, sizeof(*out));
    out->peek_enabled = acc->peek_enabled;
    out->count = (uint8_t)acc->policy_count;
    for (i = 0u; i < acc->policy_count; i++)
    {
        out->items[i] = acc->policy[i];
    }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_temp_consume(lock_access_t *acc, const char *ref,
                                          uint8_t expected_left, uint8_t new_left)
{
    int idx;
    lock_access_temp_record_t saved; /* 仅备份被改动的单条，避免 ~2KB 整表栈备份 */
    uint16_t saved_count;
    uint16_t rc_i;
    uint16_t rc_c;
    int remove_after;

    if ((acc == NULL) || (ref == NULL)) { return LOCK_ACCESS_ERR_ARG; }
    if (!ref_valid(ref)) { return LOCK_ACCESS_ERR_ARG; }

    idx = policy_index(acc, ref);
    if (idx < 0) { return LOCK_ACCESS_ERR_NOTFOUND; }
    /* 仅有限次有效项可消费：不限次(max=0)不可扣；并且必须精确扣 1 次。
     * 拒绝 0->1、2->2、2->0 等异常：expected_left 须在当前有效区间，
     * new_left 必须恰为 expected_left-1。任何不满足不改内存、不落盘。 */
    if (acc->policy[idx].max_uses == 0u) { return LOCK_ACCESS_ERR_STATE; }
    if ((acc->policy[idx].left == 0u) || (acc->policy[idx].left > acc->policy[idx].max_uses))
    {
        return LOCK_ACCESS_ERR_STATE;
    }
    if (acc->policy[idx].left != expected_left) { return LOCK_ACCESS_ERR_STATE; }
    if ((uint32_t)new_left + 1u != (uint32_t)expected_left) { return LOCK_ACCESS_ERR_STATE; }

    saved = acc->policy[idx];
    saved_count = acc->policy_count;

    remove_after = (new_left == 0u) ? 1 : 0; /* 有限项扣到 0 即耗尽，从快照移除 */
    if (remove_after != 0)
    {
        policy_remove_at(acc, (uint16_t)idx);
    }
    else
    {
        acc->policy[idx].left = new_left;
    }

    if (lock_access_flush(acc) != LOCK_ACCESS_OK)
    {
        if (remove_after != 0)
        {
            /* 将删除的单条插回原位并恢复计数，避免整表备份。 */
            rc_c = acc->policy_count;
            for (rc_i = rc_c; rc_i > (uint16_t)idx; rc_i--)
            {
                acc->policy[rc_i] = acc->policy[rc_i - 1u];
            }
            acc->policy[idx] = saved;
            acc->policy_count = saved_count;
        }
        else
        {
            acc->policy[idx] = saved;
        }
        return LOCK_ACCESS_ERR_STORE; /* 不得授权、不得留下已扣状态 */
    }
    return LOCK_ACCESS_OK;
}

lock_access_rc_t lock_access_temp_left_set(lock_access_t *acc, const char *ref, uint8_t left)
{
    int idx;
    lock_access_temp_record_t saved; /* 仅备份被改动的单条，避免 ~2KB 整表栈备份 */
    uint16_t saved_count;
    uint16_t rc_i;
    uint16_t rc_c;
    int remove_after;

    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (!require_admin(acc)) { return LOCK_ACCESS_ERR_AUTH; }
    if (!ref_valid(ref)) { return LOCK_ACCESS_ERR_ARG; }

    idx = policy_index(acc, ref);
    if (idx < 0) { return LOCK_ACCESS_ERR_NOTFOUND; } /* 无完整记录不能凭空创建，改用 policy_store */
    if (acc->policy[idx].max_uses == 0u)
    {
        if (left != 0u) { return LOCK_ACCESS_ERR_ARG; } /* 不限项 left 恒 0 */
    }
    else if (left > acc->policy[idx].max_uses)
    {
        return LOCK_ACCESS_ERR_ARG; /* 有限项 left 不得超过上限 */
    }

    saved = acc->policy[idx];
    saved_count = acc->policy_count;

    remove_after = ((acc->policy[idx].max_uses != 0u) && (left == 0u)) ? 1 : 0;
    if (remove_after != 0)
    {
        policy_remove_at(acc, (uint16_t)idx); /* 管理置 0 = 耗尽移除 */
    }
    else
    {
        acc->policy[idx].left = left;
    }

    if (lock_access_flush(acc) != LOCK_ACCESS_OK)
    {
        if (remove_after != 0)
        {
            rc_c = acc->policy_count;
            for (rc_i = rc_c; rc_i > (uint16_t)idx; rc_i--)
            {
                acc->policy[rc_i] = acc->policy[rc_i - 1u];
            }
            acc->policy[idx] = saved;
            acc->policy_count = saved_count;
        }
        else
        {
            acc->policy[idx] = saved;
        }
        return LOCK_ACCESS_ERR_STORE;
    }
    return LOCK_ACCESS_OK;
}

int lock_access_temp_left_get(const lock_access_t *acc, const char *ref, uint8_t *out_left)
{
    int idx;

    if (acc == NULL) { return 0; }
    idx = policy_index(acc, ref);
    if (idx < 0) { return 0; }
    if (out_left != NULL) { *out_left = acc->policy[idx].left; }
    return 1;
}

int lock_access_policy_peek(const lock_access_t *acc)
{
    return (acc != NULL) ? (int)acc->peek_enabled : 0;
}

void lock_access_policy_set_peek(lock_access_t *acc, int enabled)
{
    if (acc != NULL) { acc->peek_enabled = (uint8_t)((enabled != 0) ? 1u : 0u); }
}

/* ------------------------------------------------------------------ */
/* 事件游标                                                            */
/* ------------------------------------------------------------------ */

lock_access_rc_t lock_access_event_high_water_set(lock_access_t *acc, uint64_t last_id,
                                                  uint64_t evicted_through)
{
    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if ((last_id > 9007199254740991ULL) || (evicted_through > last_id))
    {
        return LOCK_ACCESS_ERR_ARG;
    }
    acc->event_last_id = last_id;
    acc->event_evicted_through = evicted_through;
    return LOCK_ACCESS_OK;
}

void lock_access_event_high_water_get(const lock_access_t *acc, uint64_t *last_id,
                                      uint64_t *evicted_through)
{
    if (last_id != NULL) { *last_id = (acc != NULL) ? acc->event_last_id : 0u; }
    if (evicted_through != NULL) { *evicted_through = (acc != NULL) ? acc->event_evicted_through : 0u; }
}

lock_access_rc_t lock_access_event_cursor_set(lock_access_t *acc, uint64_t cursor)
{
    if (acc == NULL) { return LOCK_ACCESS_ERR_ARG; }
    acc->event_cursor = cursor;
    return LOCK_ACCESS_OK;
}

uint64_t lock_access_event_cursor(const lock_access_t *acc)
{
    return (acc != NULL) ? acc->event_cursor : 0u;
}
#endif /* LOCK_INTEG || LOCK_ACCESS_HOST_TEST || LOCK_ACCESS_INTEG */
