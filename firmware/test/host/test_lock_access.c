/*
 * test_lock_access.c — 人员权限 / 动态凭据 / 完整临时码策略 / 模拟持久化主机测试。
 *
 * 覆盖 docs/27 §3 A1~A4、2026-12-26 联合验收整改项与新增回归：
 *   A1 同名人员/绑定/归属/未登录拒绝；A2 删除人员 vs 撤销通行；A3 改密清卡重启；A4 文件脱敏。
 *   问题1 存储错误区分（路径错误/读失败/未知版本/截断 均不装演示）；有效空清单不恢复默认卡。
 *   问题2 写失败保留旧快照、消费失败回滚；问题3 管理员退出后本地扣次（内部消费不依赖 admin）。
 *   问题4 完整策略快照持久化（校验值/ref/截止/上限/余量/防窥）；问题5 40 次发放核销不溢出。
 *   问题6 40 次新增删除人员不溢出、编号不复用、网关指定编号；问题7 姓名码点/字符集/ref 小写校验。
 *
 * 独立进程重启（--write/--read）验证完整临时码策略跨进程恢复。校验值一律用虚构种子字节。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "lock_access.h"
#include "lock_pin_limits.h"
#include "sim_store.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do { g_checks++; if (!(cond)) { g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const uint8_t CARD_A[4] = { 0x93u, 0x6Au, 0x65u, 0x16u };
static const uint8_t CARD_B[4] = { 0x53u, 0x3Au, 0x58u, 0x16u };

/* ---- 内存存储后端 ---- */
typedef struct
{
    char data[LOCK_ACCESS_SNAPSHOT_MAX];
    int  exist;
    int  fail_write;
    int  force_read_err;
} mem_store_t;

static int mem_read(void *ctx, char *buf, uint32_t cap, uint32_t *out_len)
{
    mem_store_t *m = (mem_store_t *)ctx;
    size_t n;

    if (m->force_read_err != 0) { return LOCK_ACCESS_STORE_ERR; }
    if (m->exist == 0) { return LOCK_ACCESS_STORE_NOTFOUND; }
    n = strlen(m->data);
    if (n >= (size_t)cap) { n = (size_t)cap - 1u; }
    memcpy(buf, m->data, n);
    buf[n] = '\0';
    if (out_len != NULL) { *out_len = (uint32_t)n; }
    return LOCK_ACCESS_STORE_OK;
}

static int mem_write(void *ctx, const char *buf, uint32_t len)
{
    mem_store_t *m = (mem_store_t *)ctx;

    if (m->fail_write != 0) { return -1; }
    if ((size_t)len >= sizeof(m->data)) { return -1; }
    memcpy(m->data, buf, (size_t)len);
    m->data[len] = '\0';
    m->exist = 1;
    return 0;
}

static void mem_bind(mem_store_t *m, lock_access_store_t *be)
{
    be->read = mem_read;
    be->write = mem_write;
    be->ctx = m;
}

static void mem_set(mem_store_t *m, const char *s)
{
    memset(m, 0, sizeof(*m));
    (void)snprintf(m->data, sizeof(m->data), "%s", s);
    m->exist = 1;
}

static void jp(char *out, size_t cap, const char *dir, const char *name)
{
    (void)snprintf(out, cap, "%s/%s", dir, name);
}

static lock_access_t g_acc;
static mem_store_t   g_mem;

/* ---- 策略快照构造/校验（校验值用虚构种子字节）---- */
static void snap_add(lock_access_policy_snapshot_t *s, const char *ref, uint32_t expire,
                     uint8_t maxu, uint8_t left, uint8_t seed)
{
    lock_access_temp_record_t *t = &s->items[s->count];
    uint32_t i;

    memset(t, 0, sizeof(*t));
    (void)snprintf(t->ref, sizeof(t->ref), "%s", ref);
    t->expire_sec = expire;
    t->max_uses = maxu;
    t->left = left;
    t->pin_len = (uint8_t)LOCK_PIN_DEFAULT_LEN; /* 默认构造六位临时码；长码用例单独改 pin_len */
    for (i = 0u; i < LOCK_ACCESS_VERIFIER_BYTES; i++) { t->verifier[i] = (uint8_t)(seed + i); }
    s->count++;
}

static int verifier_eq(const lock_access_temp_record_t *t, uint8_t seed)
{
    uint32_t i;

    for (i = 0u; i < LOCK_ACCESS_VERIFIER_BYTES; i++)
    {
        if (t->verifier[i] != (uint8_t)(seed + i)) { return 0; }
    }
    return 1;
}

static void make_name(char *buf, int n)
{
    int i;

    for (i = 0; i < n; i++) { buf[i] = (char)('a' + (i % 26)); }
    buf[n] = '\0';
}

/* ------------------------------------------------------------------ */
static void test_demo_compat(void)
{
    lock_access_store_t be;
    uint8_t right[LOCK_ACCESS_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 6u };
    uint8_t wrong[LOCK_ACCESS_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 7u };
    const uint8_t unknown[4] = { 0xDEu, 0xADu, 0xBEu, 0xEFu };
    uint8_t seven[7] = { 0x93u, 0x6Au, 0x65u, 0x16u, 0u, 0u, 0u };
    uint32_t g = 0u;

    printf("== 演示初始凭据兼容 v0.3.7 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, CARD_A, 4u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, CARD_B, 4u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, unknown, 4u) == 0);
    CHECK(lock_access_card_authorize(&g_acc, seven, 7u) == 0);
    CHECK(lock_access_pin_authorize(&g_acc, right, LOCK_ACCESS_PIN_LEN) == 1);
    CHECK(lock_access_pin_authorize(&g_acc, wrong, LOCK_ACCESS_PIN_LEN) == 0);
    /* 演示指纹页 0（未绑定）：整机识别 M2_FINGER 页 0；未知页号不得视为已授权。 */
    CHECK(lock_access_fp_lookup(&g_acc, 0u, &g) == 1 && g == 0u);
    CHECK(lock_access_fp_lookup(&g_acc, 1u, &g) == 0);
}

/* ------------------------------------------------------------------ */
static void test_A1(void)
{
    lock_access_store_t be;
    uint32_t u1 = 0u, u2 = 0u, g = 0u;
    const uint8_t c1[4] = { 1u, 2u, 3u, 4u };
    const uint8_t c2[4] = { 5u, 6u, 7u, 8u };

    printf("== A1 同名人员 + 绑定 + 归属 + 未登录拒绝 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);

    CHECK(lock_access_user_add(&g_acc, "张三", &u1) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_access_card_add(&g_acc, c1, 4u, 0u) == LOCK_ACCESS_ERR_AUTH);

    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "张三", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add(&g_acc, "张三", &u2) == LOCK_ACCESS_OK);
    CHECK(u1 != u2);
    CHECK(u1 == 100u);
    CHECK(u2 == 101u);

    CHECK(lock_access_card_add(&g_acc, c1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c2, 4u, u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 7u, u1) == LOCK_ACCESS_OK);

    CHECK(lock_access_card_lookup(&g_acc, c1, 4u, &g) == 1 && g == u1);
    CHECK(lock_access_card_lookup(&g_acc, c2, 4u, &g) == 1 && g == u2);
    CHECK(lock_access_fp_lookup(&g_acc, 7u, &g) == 1 && g == u1);
}

/* ------------------------------------------------------------------ */
static void test_A2(void)
{
    lock_access_store_t be;
    uint32_t u1 = 0u, u2 = 0u, g = 0u;
    uint16_t removed = 0u;
    int pin_reset = 0;
    const uint8_t c1[4] = { 1u, 2u, 3u, 4u };
    const uint8_t c2[4] = { 5u, 6u, 7u, 8u };

    printf("== A2 删除人员(解绑+回收) vs 撤销通行 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);

    CHECK(lock_access_user_add(&g_acc, "李四", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add(&g_acc, "王五", &u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c2, 4u, u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 7u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_count(&g_acc) == 2u);

    CHECK(lock_access_user_delete(&g_acc, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_exists(&g_acc, u1) == 0);
    CHECK(lock_access_user_count(&g_acc) == 1u);          /* 删除回收槽位 */
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 1); /* 卡本体保留 */
    g = 999u;
    CHECK(lock_access_card_lookup(&g_acc, c1, 4u, &g) == 1 && g == 0u);
    CHECK(lock_access_fp_lookup(&g_acc, 7u, &g) == 1 && g == 0u);

    removed = 0u;
    pin_reset = 0;
    CHECK(lock_access_user_revoke(&g_acc, u2, &removed, &pin_reset) == LOCK_ACCESS_OK);
    CHECK(removed == 1u);
    CHECK(pin_reset == 0);
    CHECK(lock_access_card_authorize(&g_acc, c2, 4u) == 0);
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 1);
    CHECK(lock_access_fp_lookup(&g_acc, 7u, &g) == 1);
    CHECK(lock_access_user_exists(&g_acc, u2) == 1);
}

/* ------------------------------------------------------------------ */
static void test_A3_A4(const char *dir)
{
    sim_store_ctx_t ctx;
    lock_access_store_t be;
    lock_access_t acc2;
    char path[560];
    static char fb[LOCK_ACCESS_SNAPSHOT_MAX];
    FILE *f;
    size_t n;
    uint32_t u = 0u, g = 0u;
    uint8_t newpin[LOCK_ACCESS_PIN_LEN] = { 6u, 5u, 4u, 3u, 2u, 1u };
    uint8_t oldpin[LOCK_ACCESS_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 6u };

    printf("== A3 改 PIN / 删光卡 / 重启；A4 文件脱敏 ==\n");
    jp(path, sizeof(path), dir, "lock_access_state.txt");
    (void)remove(path);

    sim_store_init(&ctx, path);
    sim_store_bind(&ctx, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_count(&g_acc) == 4u);
    lock_access_admin_set_online(&g_acc, 1);

    CHECK(lock_access_user_add(&g_acc, "赵六", &u) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 12u, u) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_set(&g_acc, newpin, LOCK_ACCESS_PIN_LEN, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_clear(&g_acc) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    memset(&g_acc, 0, sizeof(g_acc));

    f = fopen(path, "rb");
    CHECK(f != NULL);
    n = 0u;
    if (f != NULL) { n = fread(fb, 1u, sizeof(fb) - 1u, f); fb[n] = '\0'; (void)fclose(f); }
    CHECK(n > 0u);
    CHECK(strstr(fb, "123456") == NULL);
    CHECK(strstr(fb, "654321") == NULL);
    CHECK(strstr(fb, "admin") == NULL && strstr(fb, "ADMIN") == NULL);
    CHECK(strstr(fb, "token") == NULL && strstr(fb, "TOKEN") == NULL);
    CHECK(strstr(fb, "F 12 ") != NULL);
    CHECK(strstr(fb, "tpl") == NULL && strstr(fb, "template") == NULL);
    CHECK(strstr(fb, "PD ") != NULL);

    CHECK(lock_access_init(&acc2, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_verify(&acc2, newpin, LOCK_ACCESS_PIN_LEN, &g) == 1);
    CHECK(lock_access_pin_verify(&acc2, oldpin, LOCK_ACCESS_PIN_LEN, &g) == 0);
    CHECK(lock_access_card_count(&acc2) == 0u);
    CHECK(lock_access_admin_is_online(&acc2) == 0);
    CHECK(lock_access_user_add(&acc2, "x", &g) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_access_user_exists(&acc2, u) == 1);
    CHECK(lock_access_fp_lookup(&acc2, 12u, &g) == 1 && g == u);
    (void)remove(path);
}

/* ------------------------------------------------------------------ */
static void test_roundtrip_and_empty(void)
{
    lock_access_store_t be;
    lock_access_t b;
    static char s1[LOCK_ACCESS_SNAPSHOT_MAX];
    static char s2[LOCK_ACCESS_SNAPSHOT_MAX];
    uint32_t l1 = 0u, l2 = 0u;

    printf("== 序列化往返 + 空卡列表不恢复默认 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_count(&g_acc) == 4u);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_card_clear(&g_acc) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    CHECK(lock_access_init(&b, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_count(&b) == 0u);
    CHECK(lock_access_serialize(&b, s1, sizeof(s1), &l1) == LOCK_ACCESS_OK);
    CHECK(lock_access_deserialize(&b, s1, l1) == LOCK_ACCESS_OK);
    CHECK(lock_access_serialize(&b, s2, sizeof(s2), &l2) == LOCK_ACCESS_OK);
    CHECK(l1 == l2 && strcmp(s1, s2) == 0);
}

/* ------------------------------------------------------------------ */
static void test_revoke_pin_needs_reset(void)
{
    lock_access_store_t be;
    uint32_t u = 0u;
    uint16_t removed = 0u;
    int pin_reset = 0;
    uint8_t pin[LOCK_ACCESS_PIN_LEN] = { 2u, 2u, 2u, 2u, 2u, 2u };

    printf("== 撤销通行：绑定普通 PIN 未改密返回 ERR_STATE ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "孙七", &u) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_set(&g_acc, pin, LOCK_ACCESS_PIN_LEN, u) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_revoke(&g_acc, u, &removed, &pin_reset) == LOCK_ACCESS_ERR_STATE);
    CHECK(pin_reset == 1);
    CHECK(removed == 0u);
}

/* ------------------------------------------------------------------ */
static void test_storage_errors(const char *dir)
{
    lock_access_store_t be;
    sim_store_ctx_t ctx;
    char nd[560];
    char ndc[600];
    FILE *f;

    printf("== 问题1 存储错误区分（不装演示数据）==\n");

    /* 路径错误：上级是普通文件（ENOTDIR）→ ERR_STORE，不装演示。 */
    jp(nd, sizeof(nd), dir, "notadir");
    jp(ndc, sizeof(ndc), dir, "notadir/child");
    f = fopen(nd, "wb");
    CHECK(f != NULL);
    if (f != NULL) { (void)fputs("x", f); (void)fclose(f); }
    sim_store_init(&ctx, ndc);
    sim_store_bind(&ctx, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u);
    CHECK(lock_access_pin_is_set(&g_acc) == 0);
    (void)remove(nd);

    /* 读取失败 → ERR_STORE，不装演示。 */
    memset(&g_mem, 0, sizeof(g_mem));
    g_mem.force_read_err = 1;
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u && lock_access_pin_is_set(&g_acc) == 0);

    /* 未知版本 LA2 → ERR_FORMAT，不装演示。 */
    mem_set(&g_mem, "LA2\n");
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_ERR_FORMAT);
    CHECK(lock_access_card_count(&g_acc) == 0u && lock_access_pin_is_set(&g_acc) == 0);

    /* 截断/记录非法 → ERR_FORMAT。 */
    mem_set(&g_mem, "LA1\nNU 5\nP 100 0\n");
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_ERR_FORMAT);

    /* 有效空清单（存在但为空）→ OK 且不恢复默认卡。 */
    mem_set(&g_mem, "LA1\nNU 100\n");
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_count(&g_acc) == 0u);
}

/* ------------------------------------------------------------------ */
static void test_write_fail_preserves(void)
{
    lock_access_store_t be;
    lock_access_t acc2;
    static char oldcp[LOCK_ACCESS_SNAPSHOT_MAX];
    uint8_t newpin[LOCK_ACCESS_PIN_LEN] = { 9u, 9u, 9u, 9u, 9u, 9u };
    uint8_t oldpin[LOCK_ACCESS_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 6u };
    lock_access_policy_snapshot_t snap;
    uint32_t g = 0u;

    printf("== 问题2 写失败保留旧快照 / 消费失败回滚 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK); /* 落演示快照 */
    (void)snprintf(oldcp, sizeof(oldcp), "%s", g_mem.data);

    g_mem.fail_write = 1;
    CHECK(lock_access_pin_set(&g_acc, newpin, LOCK_ACCESS_PIN_LEN, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    CHECK(strcmp(g_mem.data, oldcp) == 0);              /* 旧快照未变 */

    /* 重新加载旧快照：旧 PIN 有效、新 PIN 无效。 */
    g_mem.fail_write = 0;
    CHECK(lock_access_init(&acc2, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_verify(&acc2, oldpin, LOCK_ACCESS_PIN_LEN, &g) == 1);
    CHECK(lock_access_pin_verify(&acc2, newpin, LOCK_ACCESS_PIN_LEN, &g) == 0);

    /* 策略落盘失败回滚。 */
    g_mem.fail_write = 1;
    memset(&snap, 0, sizeof(snap));
    snap_add(&snap, "t00000000000000aa", 100u, 1u, 1u, 0x10u);
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_ERR_STORE);
    CHECK(g_acc.policy_count == 0u);

    /* 消费落盘失败回滚（余量保持原值）。 */
    g_mem.fail_write = 0;
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);
    g_mem.fail_write = 1;
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000aa", 1u, 0u) == LOCK_ACCESS_ERR_STORE);
    CHECK(g_acc.policy_count == 1u && g_acc.policy[0].left == 1u);
}

/* ------------------------------------------------------------------ */
static void test_consume_offline(void)
{
    lock_access_store_t be;
    lock_access_policy_snapshot_t snap;
    uint8_t left = 99u;

    printf("== 问题3 管理员退出后本地扣次（内部消费不依赖 admin）==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    memset(&snap, 0, sizeof(snap));
    snap_add(&snap, "t0000000000000001", 1700000000u, 1u, 1u, 0x30u);
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);

    lock_access_admin_set_online(&g_acc, 0); /* 管理员退出 */
    CHECK(lock_access_admin_is_online(&g_acc) == 0);
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000001", 1u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_temp_left_get(&g_acc, "t0000000000000001", &left) == 0); /* 耗尽后释放 */
    /* 管理增改仍需登录。 */
    CHECK(lock_access_temp_left_set(&g_acc, "t0000000000000001", 1u) == LOCK_ACCESS_ERR_AUTH);
}

/* ------------------------------------------------------------------ */
static void test_policy_persist(void)
{
    lock_access_store_t be;
    lock_access_policy_snapshot_t in;
    lock_access_policy_snapshot_t out;

    printf("== 问题4 完整策略快照持久化（含校验值/防窥）==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    memset(&in, 0, sizeof(in));
    in.peek_enabled = 1u;
    snap_add(&in, "t0000000000000001", 4102444800u, 2u, 2u, 0xA0u);
    snap_add(&in, "t0000000000000002", 1700000000u, 0u, 0u, 0x50u);
    CHECK(lock_access_policy_store(&g_acc, &in) == LOCK_ACCESS_OK);
    CHECK(strstr(g_mem.data, "TR ") != NULL);
    CHECK(strstr(g_mem.data, "PK 1") != NULL);

    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK); /* 从文件重载 */
    memset(&out, 0, sizeof(out));
    CHECK(lock_access_policy_load(&g_acc, &out) == LOCK_ACCESS_OK);
    CHECK(out.peek_enabled == 1u);
    CHECK(out.count == 2u);
    CHECK(strcmp(out.items[0].ref, "t0000000000000001") == 0);
    CHECK(out.items[0].expire_sec == 4102444800u);
    CHECK(out.items[0].max_uses == 2u && out.items[0].left == 2u);
    CHECK(verifier_eq(&out.items[0], 0xA0u));
    CHECK(strcmp(out.items[1].ref, "t0000000000000002") == 0);
    CHECK(verifier_eq(&out.items[1], 0x50u));
    /* 文件不含明文 PIN（校验值为虚构种子，非数字串）。 */
    CHECK(strstr(g_mem.data, "123456") == NULL);
}

/* ------------------------------------------------------------------ */
static void test_capacity_release(void)
{
    lock_access_store_t be;
    lock_access_policy_snapshot_t snap;
    char ref[18];
    int i;
    int all_ok = 1;

    printf("== 问题5 连续 40 次发放并核销一次码（不溢出）==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);

    for (i = 0; i < 40; i++)
    {
        (void)snprintf(ref, sizeof(ref), "t%016x", (unsigned)i + 1u);
        lock_access_admin_set_online(&g_acc, 1);
        memset(&snap, 0, sizeof(snap));
        snap_add(&snap, ref, 1700000000u, 1u, 1u, (uint8_t)i);
        if (lock_access_policy_store(&g_acc, &snap) != LOCK_ACCESS_OK) { all_ok = 0; break; }
        lock_access_admin_set_online(&g_acc, 0);
        if (lock_access_temp_consume(&g_acc, ref, 1u, 0u) != LOCK_ACCESS_OK) { all_ok = 0; break; }
        if (g_acc.policy_count != 0u) { all_ok = 0; break; } /* 耗尽即释放 */
    }
    CHECK(all_ok == 1);

    /* 32 条同时有效可存；第 33 条快照非法（count>32）被拒。 */
    {
        lock_access_policy_snapshot_t big;
        int k;

        lock_access_admin_set_online(&g_acc, 1);
        memset(&big, 0, sizeof(big));
        for (k = 0; k < 32; k++)
        {
            (void)snprintf(ref, sizeof(ref), "t%016x", (unsigned)(0x100 + k));
            snap_add(&big, ref, 1700000000u, 0u, 0u, (uint8_t)k);
        }
        CHECK(lock_access_policy_store(&g_acc, &big) == LOCK_ACCESS_OK);
        big.count = (uint8_t)(LOCK_ACCESS_MAX_TEMPS + 1u); /* count=33 非法 */
        CHECK(lock_access_policy_store(&g_acc, &big) == LOCK_ACCESS_ERR_ARG);
    }
}

/* ------------------------------------------------------------------ */
static void test_user_slot_recycle(void)
{
    lock_access_store_t be;
    uint32_t id = 0u;
    int i;
    int all_ok = 1;

    printf("== 问题6 连续 40 次新增删除人员（不溢出，编号不复用）==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);

    for (i = 0; i < 40; i++)
    {
        if (lock_access_user_add(&g_acc, "tester", &id) != LOCK_ACCESS_OK) { all_ok = 0; break; }
        if (lock_access_user_delete(&g_acc, id) != LOCK_ACCESS_OK) { all_ok = 0; break; }
        if (lock_access_user_count(&g_acc) != 0u) { all_ok = 0; break; }
    }
    CHECK(all_ok == 1);

    /* 编号不复用：100 曾分配给已删除人员，不可再指定。 */
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, "reuse") == LOCK_ACCESS_ERR_CONFLICT);
    /* 网关指定新编号成功，删除后仍不可复用。 */
    CHECK(lock_access_user_add_with_id(&g_acc, 500u, "网关五百") == LOCK_ACCESS_OK);
    CHECK(lock_access_user_delete(&g_acc, 500u) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add_with_id(&g_acc, 500u, "again") == LOCK_ACCESS_ERR_CONFLICT);
}

/* ------------------------------------------------------------------ */
static void test_name_ref_validation(void)
{
    lock_access_store_t be;
    char name[128];
    uint32_t id = 0u;

    printf("== 问题7 姓名码点/字符集 与 ref 小写校验 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);

    make_name(name, 24);
    CHECK(lock_access_user_add(&g_acc, name, &id) == LOCK_ACCESS_OK); /* 24 码点合法 */
    make_name(name, 25);
    CHECK(lock_access_user_add(&g_acc, name, &id) == LOCK_ACCESS_ERR_ARG); /* 25 码点超限 */
    CHECK(lock_access_user_add(&g_acc, "name!", &id) == LOCK_ACCESS_ERR_ARG); /* 非法字符 */
    CHECK(lock_access_user_add(&g_acc, "张三", &id) == LOCK_ACCESS_OK); /* 中文合法 */

    CHECK(lock_access_temp_left_set(&g_acc, "tFFFFFFFFFFFFFFFF", 1u) == LOCK_ACCESS_ERR_ARG); /* 大写 ref 非法 */
    {
        lock_access_policy_snapshot_t rsnap;
        memset(&rsnap, 0, sizeof(rsnap));
        snap_add(&rsnap, "t0000000000000001", 1700000000u, 2u, 2u, 0x11u);
        CHECK(lock_access_policy_store(&g_acc, &rsnap) == LOCK_ACCESS_OK);
        CHECK(lock_access_temp_left_set(&g_acc, "t0000000000000001", 1u) == LOCK_ACCESS_OK); /* 有限项改余量 */
        CHECK(lock_access_temp_left_set(&g_acc, "t0000000000000001", 9u) == LOCK_ACCESS_ERR_ARG); /* 超上限 */
        CHECK(lock_access_temp_left_set(&g_acc, "t0000000000000002", 1u) == LOCK_ACCESS_ERR_NOTFOUND); /* 不存在 */
    }
}

/* ------------------------------------------------------------------ */
static void test_consume_strict(void)
{
    lock_access_store_t be;
    lock_access_policy_snapshot_t snap;
    static char old[LOCK_ACCESS_SNAPSHOT_MAX];
    uint8_t left = 0u;

    printf("== 第三轮-1 temp_consume 仅有限次精确扣 1、异常保持数据不变 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    memset(&snap, 0, sizeof(snap));
    snap_add(&snap, "t0000000000000001", 1700000000u, 2u, 2u, 0x21u); /* 有限 2 */
    snap_add(&snap, "t0000000000000002", 1700000000u, 0u, 0u, 0x22u); /* 不限 */
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);
    (void)snprintf(old, sizeof(old), "%s", g_mem.data);

    /* 异常消费：2->2、2->0、不限 0->1、期望不符 全部拒绝。 */
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000001", 2u, 2u) == LOCK_ACCESS_ERR_STATE);
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000001", 2u, 0u) == LOCK_ACCESS_ERR_STATE);
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000002", 0u, 1u) == LOCK_ACCESS_ERR_STATE);
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000001", 1u, 0u) == LOCK_ACCESS_ERR_STATE);
    CHECK(g_acc.policy_count == 2u && g_acc.policy[0].left == 2u);
    CHECK(strcmp(g_mem.data, old) == 0); /* 文件不变 */

    /* 写失败回滚：合法 2->1 但落盘失败，内存/文件保持。 */
    g_mem.fail_write = 1;
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000001", 2u, 1u) == LOCK_ACCESS_ERR_STORE);
    CHECK(g_acc.policy_count == 2u && g_acc.policy[0].left == 2u && strcmp(g_mem.data, old) == 0);
    g_mem.fail_write = 0;

    /* 正常 2->1，再 1->0 删除；不存在/重复拒绝。 */
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000001", 2u, 1u) == LOCK_ACCESS_OK);
    CHECK(g_acc.policy[0].left == 1u);
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000001", 1u, 0u) == LOCK_ACCESS_OK);
    CHECK(g_acc.policy_count == 1u && strcmp(g_acc.policy[0].ref, "t0000000000000002") == 0);
    CHECK(lock_access_temp_consume(&g_acc, "t0000000000000001", 2u, 1u) == LOCK_ACCESS_ERR_NOTFOUND);
    left = 9u;
    CHECK(lock_access_temp_left_get(&g_acc, "t0000000000000002", &left) == 1 && left == 0u);
}

/* ------------------------------------------------------------------ */
static void test_snapshot_validate_align(void)
{
    lock_access_store_t be;
    lock_access_policy_snapshot_t snap;
    static char old[LOCK_ACCESS_SNAPSHOT_MAX];
    lock_access_t d;
    static const char bad_tr[] =
        "LA1\nNU 100\nTR t0000000000000001 1700000000 2 3 "
        "0000000000000000000000000000000000000000000000000000000000000000\n";

    printf("== 第三轮-2 快照校验与 03 一致 + 截断/合法空清单 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    memset(&snap, 0, sizeof(snap));
    snap_add(&snap, "t0000000000000001", 1700000000u, 2u, 2u, 0x31u);
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);
    (void)snprintf(old, sizeof(old), "%s", g_mem.data);

    /* 有限项 left>max 拒绝。 */
    snap.items[0].left = 3u;
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_ERR_ARG);
    CHECK(g_acc.policy_count == 1u && g_acc.policy[0].left == 2u && strcmp(g_mem.data, old) == 0);
    /* 不限项 left!=0 拒绝。 */
    snap.items[0].max_uses = 0u;
    snap.items[0].left = 1u;
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_ERR_ARG);
    CHECK(g_acc.policy_count == 1u && strcmp(g_mem.data, old) == 0);
    /* expire_sec==0 拒绝。 */
    snap.items[0].max_uses = 1u;
    snap.items[0].left = 1u;
    snap.items[0].expire_sec = 0u;
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_ERR_ARG);
    /* 重复 ref 拒绝。 */
    memset(&snap, 0, sizeof(snap));
    snap_add(&snap, "t0000000000000001", 1700000000u, 1u, 1u, 0x31u);
    snap_add(&snap, "t0000000000000001", 1700000000u, 1u, 1u, 0x32u);
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_ERR_ARG);
    CHECK(g_acc.policy_count == 1u && strcmp(g_mem.data, old) == 0);

    /* 仅版本行截断 → FORMAT 且不改；合法空清单 → OK 空；非法 TR → FORMAT 且不改。 */
    CHECK(lock_access_init(&d, NULL) == LOCK_ACCESS_OK); /* 演示 4 卡 */
    CHECK(lock_access_deserialize(&d, "LA1\n", 4u) == LOCK_ACCESS_ERR_FORMAT);
    CHECK(lock_access_card_count(&d) == 4u);
    CHECK(lock_access_deserialize(&d, "LA1\nNU 100\n", 11u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_count(&d) == 0u && lock_access_pin_is_set(&d) == 0);
    CHECK(lock_access_deserialize(&d, bad_tr, (uint32_t)strlen(bad_tr)) == LOCK_ACCESS_ERR_FORMAT);
    CHECK(lock_access_card_count(&d) == 0u); /* 非法 TR 未改动 */
}

/* ------------------------------------------------------------------ */
static void test_event_cursor_wide(void)
{
    lock_access_store_t be;
    uint64_t big = 0x100000001ULL; /* 2^32 + 1 */

    printf("== 第三轮-4 事件游标 64 位跨 2^32 保存重启 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_event_cursor_set(&g_acc, big) == LOCK_ACCESS_OK);
    CHECK(lock_access_event_cursor(&g_acc) == big);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    CHECK(strstr(g_mem.data, "EC 4294967297") != NULL); /* 2^32+1 未截断 */
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK); /* 重启 */
    CHECK(lock_access_event_cursor(&g_acc) == big);
}

/* 设备事件号高水位（EL 行）：保存/重启恢复、旧快照缺省 0、非法值拒绝、不覆盖接收端游标。 */
static void test_event_high_water(void)
{
    lock_access_store_t be;
    lock_access_t d;
    uint64_t last = 0u;
    uint64_t ev = 0u;

    printf("== 01 集成-事件号高水位 EL 序列化 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_event_high_water_set(&g_acc, 42u, 17u) == LOCK_ACCESS_OK);
    CHECK(lock_access_event_cursor_set(&g_acc, 9u) == LOCK_ACCESS_OK); /* 接收端游标独立 */
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    CHECK(strstr(g_mem.data, "EL 42 17") != NULL);
    CHECK(strstr(g_mem.data, "EC 9") != NULL);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK); /* 重启 */
    lock_access_event_high_water_get(&g_acc, &last, &ev);
    CHECK(last == 42u && ev == 17u);
    CHECK(lock_access_event_cursor(&g_acc) == 9u);

    /* 非法：evicted > last / 超过 2^53-1 / NULL：拒绝且不修改。 */
    CHECK(lock_access_event_high_water_set(&g_acc, 5u, 6u) == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_event_high_water_set(&g_acc, 9007199254740992ULL, 0u) == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_event_high_water_set(NULL, 1u, 0u) == LOCK_ACCESS_ERR_ARG);
    lock_access_event_high_water_get(&g_acc, &last, &ev);
    CHECK(last == 42u && ev == 17u);

    /* 旧快照无 EL 行：默认 0（向后兼容）。 */
    CHECK(lock_access_deserialize(&d, "LA1\nNU 100\n", 11u) == LOCK_ACCESS_OK);
    lock_access_event_high_water_get(&d, &last, &ev);
    CHECK(last == 0u && ev == 0u);

    /* 非法 EL 行拒绝。 */
    {
        const char *bad = "LA1\nNU 100\nEL 5 9\n";
        CHECK(lock_access_deserialize(&d, bad, (uint32_t)strlen(bad)) == LOCK_ACCESS_ERR_FORMAT);
    }
}

/* B1：旧格式 LA1 固定向量兼容（docs/42 §3 B1）。
 * 自造盐、六位含前导零普通码 012345、虚构用户 7、固定 verifier；快照与摘要常量在测试外
 * 按旧版算法一次性生成后写死为字面量，不由待测序列化器在测试时回生成；仅用内存存储。 */
static void test_legacy_la1_fixed_vector(void)
{
    static const char legacy[] =
        "LA1\n"
        "NU 12\n"
        "EC 1234567890123\n"
        "EL 987654 321\n"
        "PS a55ac33c\n"
        "PD aad236c68b804fe3\n"
        "PSET 1\n"
        "PB 7\n"
        "PK 1\n"
        "USED 5\n"
        "USED 7\n"
        "P 7 0 alice\n"
        "TR t0123456789abcdef 1900000000 3 2 "
        "00112233445566778899aabbccddeeff0f1e2d3c4b5a69788796a5b4c3d2e1f0\n";
    static const uint8_t good[6] = { 0u, 1u, 2u, 3u, 4u, 5u };
    static const uint8_t bad[6] = { 0u, 1u, 2u, 3u, 4u, 6u };
    static const uint8_t verifier[LOCK_ACCESS_VERIFIER_BYTES] =
    {
        0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u,
        0x88u, 0x99u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu,
        0x0Fu, 0x1Eu, 0x2Du, 0x3Cu, 0x4Bu, 0x5Au, 0x69u, 0x78u,
        0x87u, 0x96u, 0xA5u, 0xB4u, 0xC3u, 0xD2u, 0xE1u, 0xF0u
    };
    lock_access_store_t be;
    lock_access_t d;
    lock_access_policy_snapshot_t ps;
    uint32_t uid = 0u;
    uint32_t bound = 0u;
    uint64_t last = 0u;
    uint64_t ev = 0u;
    uint8_t left = 0u;

    printf("== B1 旧格式 LA1 固定向量兼容 ==\n");
    CHECK(LOCK_PIN_MIN_LEN == 6u);
    CHECK(LOCK_PIN_MAX_LEN == 12u);
    CHECK(LOCK_PIN_DEFAULT_LEN == 6u);
    CHECK(LOCK_PIN_INPUT_MAX == 16u);
    CHECK(LOCK_PIN_TEXT_CAP == 13u);

    mem_set(&g_mem, legacy);
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(strcmp(g_mem.data, legacy) == 0); /* 正常读取不强制重写 */

    CHECK(lock_access_event_cursor(&g_acc) == 1234567890123ULL);
    lock_access_event_high_water_get(&g_acc, &last, &ev);
    CHECK(last == 987654ULL && ev == 321ULL);
    CHECK(lock_access_pin_is_set(&g_acc) == 1);
    CHECK(lock_access_pin_bound_user(&g_acc) == 7u);
    CHECK(lock_access_pin_verify(&g_acc, good, (uint8_t)LOCK_PIN_DEFAULT_LEN, &bound) == 1);
    CHECK(bound == 7u);
    CHECK(lock_access_pin_authorize(&g_acc, good, (uint8_t)LOCK_PIN_DEFAULT_LEN) == 1);
    CHECK(lock_access_pin_verify(&g_acc, bad, (uint8_t)LOCK_PIN_DEFAULT_LEN, &bound) == 0);
    CHECK(lock_access_pin_verify(&g_acc, good, 7u, &bound) == 0); /* 旧快照仅按六位解释 */
    CHECK(lock_access_user_exists(&g_acc, 7u) == 1);
    CHECK(lock_access_user_exists(&g_acc, 5u) == 0);
    CHECK(lock_access_policy_peek(&g_acc) == 1);

    CHECK(lock_access_policy_load(&g_acc, &ps) == LOCK_ACCESS_OK);
    CHECK(ps.count == 1u);
    CHECK(strcmp(ps.items[0].ref, "t0123456789abcdef") == 0);
    CHECK(ps.items[0].expire_sec == 1900000000u);
    CHECK(ps.items[0].max_uses == 3u && ps.items[0].left == 2u);
    CHECK(memcmp(ps.items[0].verifier, verifier, sizeof(verifier)) == 0);
    CHECK(lock_access_temp_left_get(&g_acc, "t0123456789abcdef", &left) == 1 && left == 2u);

    /* USED 去重：历史编号不可复用，新编号从 NU 继续。 */
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add_with_id(&g_acc, 5u, "bob") == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_user_add_with_id(&g_acc, 7u, "bob") == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_user_add(&g_acc, "bob", &uid) == LOCK_ACCESS_OK && uid == 12u);

    /* 有限次临时码按旧快照余量扣减：2->1 落盘，重启后仍为 1。 */
    CHECK(lock_access_temp_consume(&g_acc, "t0123456789abcdef", 2u, 1u) == LOCK_ACCESS_OK);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    left = 9u;
    CHECK(lock_access_temp_left_get(&g_acc, "t0123456789abcdef", &left) == 1 && left == 1u);

    /* 未知版本拒绝（LA3；另验证 LA2 缺显式 PL 行也拒绝），且不启用默认凭据。 */
    mem_set(&g_mem, "LA3\nNU 1\n");
    mem_bind(&g_mem, &be);
    memset(&d, 0, sizeof(d));
    CHECK(lock_access_init(&d, &be) == LOCK_ACCESS_ERR_FORMAT);
    CHECK(lock_access_card_count(&d) == 0u && lock_access_pin_is_set(&d) == 0);
    mem_set(&g_mem, "LA2\nNU 1\n");
    memset(&d, 0, sizeof(d));
    CHECK(lock_access_init(&d, &be) == LOCK_ACCESS_ERR_FORMAT);
    CHECK(lock_access_card_count(&d) == 0u && lock_access_pin_is_set(&d) == 0);
}

/* 两遍解析回归：反序列化任一点失败都必须保持旧表、store、persistent、admin_online 不变；
 * 成功时 admin_online 清零且 store/persistent 保留。 */
static void test_deserialize_fail_preserves(void)
{
    lock_access_store_t be;
    lock_access_policy_snapshot_t snap;
    static lock_access_t saved;
    static char before[4096];
    static char bad[2048];
    uint32_t blen = 0u;
    uint32_t uid = 0u;
    const uint8_t card[4] = { 0xDEu, 0xADu, 0xBEu, 0xEFu };
    const char *cases[7];
    size_t i;
    size_t pos;

    printf("== 两遍解析回归：失败保持旧表 / 成功发布 ==\n");
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &be);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_card_clear(&g_acc) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add(&g_acc, "alice", &uid) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, card, 4u, uid) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 3u, uid) == LOCK_ACCESS_OK);
    memset(&snap, 0, sizeof(snap));
    snap_add(&snap, "t0000000000000001", 4102444800u, 2u, 2u, 0x77u);
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_serialize(&g_acc, before, (uint32_t)sizeof(before), &blen) == LOCK_ACCESS_OK);
    saved = g_acc;

    cases[0] = "LA3\nNU 1\n";
    cases[1] = "LA2\nNU 1\n";
    cases[2] = "LA2\nNU 1\nPL 6\nP 1 0 evil\nC zzzz 1\n"; /* 前序合法行之后出错 */
    cases[3] = "LA2\nNU 1\nPL 6\nEL 5 9\n";
    cases[4] = "LA1\nNU 1\nPL 7\n";
    cases[5] = "LA2\nNU 1\nPL 13\n";
    cases[6] = "LA2\nNU 1\nPL 6\nTR t0123456789abcdef 1900000000 1 0 "
               "00112233445566778899aabbccddeeff0f1e2d3c4b5a69788796a5b4c3d2e1f0\n";
    for (i = 0u; i < 7u; i++)
    {
        CHECK(lock_access_deserialize(&g_acc, cases[i], (uint32_t)strlen(cases[i])) == LOCK_ACCESS_ERR_FORMAT);
        CHECK(memcmp(&saved, &g_acc, sizeof(g_acc)) == 0);
    }
    /* 超出人员容量（第 33 条 P）必须在发布前拒绝。 */
    pos = (size_t)snprintf(bad, sizeof(bad), "LA2\nNU 1\nPL 6\n");
    for (i = 0u; i < 33u; i++)
    {
        pos += (size_t)snprintf(bad + pos, sizeof(bad) - pos, "P %u 0 p%u\n", (unsigned)(i + 1u), (unsigned)i);
    }
    CHECK(lock_access_deserialize(&g_acc, bad, (uint32_t)strlen(bad)) == LOCK_ACCESS_ERR_FORMAT);
    CHECK(memcmp(&saved, &g_acc, sizeof(g_acc)) == 0);

    /* 合法装载：直接发布，admin_online 清零，store/persistent 保留。 */
    {
        const char *good = "LA2\nNU 7\nPL 8\nP 7 0 bob\n";
        CHECK(lock_access_deserialize(&g_acc, good, (uint32_t)strlen(good)) == LOCK_ACCESS_OK);
        CHECK(g_acc.person_count == 1u);
        CHECK(strcmp(g_acc.persons[0].name, "bob") == 0);
        CHECK(g_acc.card_count == 0u && g_acc.fp_count == 0u && g_acc.policy_count == 0u);
        CHECK(g_acc.pin_len == 8u);
        CHECK(g_acc.admin_online == 0u);
        CHECK(g_acc.store == &be && g_acc.persistent == 1u);
        CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
        CHECK(strstr(g_mem.data, "P 7 0 bob") != NULL);
    }
}

/* ------------------------------------------------------------------ */
static int run_all(const char *dir)
{
    test_demo_compat();
    test_A1();
    test_A2();
    test_A3_A4(dir);
    test_roundtrip_and_empty();
    test_revoke_pin_needs_reset();
    test_storage_errors(dir);
    test_write_fail_preserves();
    test_consume_offline();
    test_policy_persist();
    test_capacity_release();
    test_user_slot_recycle();
    test_name_ref_validation();
    test_consume_strict();
    test_snapshot_validate_align();
    test_event_cursor_wide();
    test_event_high_water();
    test_legacy_la1_fixed_vector();
    test_deserialize_fail_preserves();
    printf("test_lock_access: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}

/* ---- 独立进程重启：写阶段 ---- */
static int phase_write(const char *dir)
{
    sim_store_ctx_t ctx;
    lock_access_store_t be;
    lock_access_t acc;
    lock_access_policy_snapshot_t snap;
    char path[560];

    jp(path, sizeof(path), dir, "lock_access.snapshot");
    (void)remove(path);
    sim_store_init(&ctx, path);
    sim_store_bind(&ctx, &be);
    if (lock_access_init(&acc, &be) != LOCK_ACCESS_OK) { printf("PHASE_WRITE_FAIL init\n"); return 1; }
    lock_access_admin_set_online(&acc, 1);
    if (lock_access_card_clear(&acc) != LOCK_ACCESS_OK) { printf("PHASE_WRITE_FAIL clear\n"); return 1; }
    memset(&snap, 0, sizeof(snap));
    snap.peek_enabled = 1u;
    snap_add(&snap, "t0000000000000001", 4102444800u, 2u, 2u, 0xA0u);
    snap_add(&snap, "t0000000000000002", 1700000000u, 0u, 0u, 0x50u);
    if (lock_access_policy_store(&acc, &snap) != LOCK_ACCESS_OK) { printf("PHASE_WRITE_FAIL store\n"); return 1; }
    printf("PHASE_WRITE_OK %s\n", path);
    return 0;
}

/* ---- 独立进程重启：读阶段（验证完整策略恢复）---- */
static int phase_read(const char *dir)
{
    sim_store_ctx_t ctx;
    lock_access_store_t be;
    lock_access_t acc;
    lock_access_policy_snapshot_t out;
    char path[560];
    int fail = 0;

    jp(path, sizeof(path), dir, "lock_access.snapshot");
    sim_store_init(&ctx, path);
    sim_store_bind(&ctx, &be);
    if (lock_access_init(&acc, &be) != LOCK_ACCESS_OK) { printf("PHASE_READ_FAIL init\n"); return 1; }
    /* 证明非演示数据：演示有 4 张卡，本文件为 0 卡。 */
    if (lock_access_card_count(&acc) != 0u) { printf("PHASE_READ_FAIL looks-demo\n"); fail = 1; }
    if (lock_access_policy_load(&acc, &out) != LOCK_ACCESS_OK) { fail = 1; }
    if (out.peek_enabled != 1u) { fail = 1; }
    if (out.count != 2u) { fail = 1; }
    else
    {
        if (strcmp(out.items[0].ref, "t0000000000000001") != 0) { fail = 1; }
        if (out.items[0].expire_sec != 4102444800u) { fail = 1; }
        if (out.items[0].max_uses != 2u || out.items[0].left != 2u) { fail = 1; }
        if (!verifier_eq(&out.items[0], 0xA0u)) { fail = 1; }
        if (strcmp(out.items[1].ref, "t0000000000000002") != 0) { fail = 1; }
        if (out.items[1].expire_sec != 1700000000u) { fail = 1; }
        if (!verifier_eq(&out.items[1], 0x50u)) { fail = 1; }
    }
    printf("PHASE_READ_%s peek=%u count=%u\n", fail ? "FAIL" : "OK",
           (unsigned)out.peek_enabled, (unsigned)out.count);
    return fail ? 1 : 0;
}

int main(int argc, char **argv)
{
    if ((argc >= 3) && (strcmp(argv[1], "--write") == 0)) { return phase_write(argv[2]); }
    if ((argc >= 3) && (strcmp(argv[1], "--read") == 0)) { return phase_read(argv[2]); }
    return run_all((argc >= 2) ? argv[1] : ".");
}
