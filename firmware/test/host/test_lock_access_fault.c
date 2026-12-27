/*
 * test_lock_access_fault.c — 人员凭据持久化「存储帧完整性 + 后端可用性 + 故障注入」主机测试（Agent 02 / L2）。
 *
 * 目的（docs/32 §6，任务书 02 节 + 独立复验整改）：
 *   1) 正常业务操作成功落盘且重启正确恢复（创建/绑卡/绑指纹/撤销/防窥/临时码余量/游标）；
 *   2) 写失败/断开后端时拒绝且状态一致（无「内存已改、磁盘仍旧」半提交）；
 *   3) 介质损坏/截断/半写/bit-flip 一律读失败，绝不静默装载演示默认权限、不回退旧权限；
 *   4) 容量/缓冲越界一律拒绝，不写未知区域；
 *   5) 【整改】持久模式后端缺失（断开 store / 缺 write）必须以 ERR_STORE 显式报错，不得假成功；
 *      显式无后端（init store==NULL）保留内存演示行为；缺 read 的持久后端不得静默装演示；
 *      恢复后同一有限码只授权一次，失败不扣次。
 *
 * 说明：本套件仅主机内存介质；真实 W25Q128 隔离区容量/布局未核实，板端接入与断电实测
 * 由 01/H1 在资源核实后完成（见 docs/32 §7/§8），本文件不接真实驱动、不编入目标固件。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "lock_access.h"
#include "lock_store_frame.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do { g_checks++; if (!(cond)) { g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

/* ---- 内存介质夹具（模拟板端隔离区；含故障注入开关）---- */
typedef struct
{
    uint8_t  med[LOCK_STORE_MEDIUM_MAX];
    uint32_t len;          /* 介质实际内容字节数 */
    int      present;      /* 0=空白（从未写）/ 1=已有内容 */
    int      fail_write;   /* 写失败注入 */
    int      force_read_err; /* 读总线错误注入 */
} mem_medium_t;

static int med_read(void *ctx, uint8_t *buf, uint32_t cap, uint32_t *out_len)
{
    mem_medium_t *m = (mem_medium_t *)ctx;

    if ((m == NULL) || (buf == NULL)) { return -1; }
    if (m->force_read_err != 0) { return -1; }
    if (m->present == 0) { return 1; } /* 空白 */
    if (m->len > cap) { return -1; }
    memcpy(buf, m->med, m->len);
    if (out_len != NULL) { *out_len = m->len; }
    return 0;
}

static int med_write(void *ctx, const uint8_t *head, uint32_t head_len,
                     const uint8_t *body, uint32_t body_len)
{
    mem_medium_t *m = (mem_medium_t *)ctx;
    uint32_t total = head_len + body_len;

    if ((m == NULL) || ((head == NULL) && (head_len != 0u)) ||
        ((body == NULL) && (body_len != 0u))) { return -1; }
    if (m->fail_write != 0) { return -1; }
    if (total > (uint32_t)sizeof(m->med)) { return -1; }
    if (head_len != 0u) { memcpy(m->med, head, head_len); }
    if (body_len != 0u) { memcpy(m->med + head_len, body, body_len); }
    m->len = total;
    m->present = 1;
    return 0;
}

static void med_bind(mem_medium_t *m, lock_store_medium_t *out)
{
    out->read = med_read;
    out->write = med_write;
    out->capacity = (uint32_t)sizeof(m->med);
    out->ctx = m;
}

static void med_reset(mem_medium_t *m)
{
    memset(m, 0, sizeof(*m));
}

/* ---- 事务辅助（供 01 集成的「备份→操作→flush→失败回滚」原子范式示范）---- */
static char g_bak[LOCK_ACCESS_SNAPSHOT_MAX];

static lock_access_rc_t txn_begin(lock_access_t *acc, uint32_t *out_len)
{
    return lock_access_serialize(acc, g_bak, (uint32_t)sizeof(g_bak), out_len);
}

static lock_access_rc_t txn_commit(lock_access_t *acc, uint32_t bak_len)
{
    lock_access_rc_t rc = lock_access_flush(acc);

    if (rc != LOCK_ACCESS_OK)
    {
        (void)lock_access_deserialize(acc, g_bak, bak_len); /* 回滚内存 */
        lock_access_admin_set_online(acc, 1);               /* 恢复登录态以便继续 */
    }
    return rc;
}

/* ---- 全局环境：内存介质 + 帧 + 后端 + 实例 ---- */
static mem_medium_t       g_med;
static lock_store_frame_t g_frame;
static lock_access_store_t g_be;
static lock_access_t      g_acc;

static void env_bind(uint32_t cap)
{
    lock_store_medium_t api;

    med_bind(&g_med, &api);
    if (cap != 0u) { api.capacity = cap; }
    lock_store_frame_init(&g_frame, &api);
    lock_store_frame_bind(&g_frame, &g_be);
}

static void env_reset(void)
{
    med_reset(&g_med);
    env_bind(0u);
}

/* ---- 策略快照构造（校验值用虚构种子字节；ref 为 't'+16 小写 hex）---- */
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
    t->pin_len = (uint8_t)LOCK_PIN_DEFAULT_LEN;
    for (i = 0u; i < LOCK_ACCESS_VERIFIER_BYTES; i++) { t->verifier[i] = (uint8_t)(seed + i); }
    s->count++;
}

/* ================================================================== */
/* CRC 已知向量                                                       */
/* ================================================================== */
static void test_crc_vector(void)
{
    static const uint8_t s[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };

    printf("== CRC32 已知向量 ==\n");
    CHECK(lock_store_frame_crc32(s, (uint32_t)sizeof(s)) == 0xCBF43926u);
    CHECK(lock_store_frame_crc32(NULL, 0u) == 0u);
}

/* ================================================================== */
/* T1 业务操作持久化 + 重启恢复                                        */
/* 覆盖：创建(同名)/绑卡/绑指纹/防窥开关/临时码余量/事件游标/重启      */
/* ================================================================== */
static void test_persist_ops(void)
{
    uint32_t u1 = 0u, u2 = 0u;
    uint8_t left = 0u;
    lock_access_policy_snapshot_t snap;
    const uint8_t c1[4] = { 1u, 2u, 3u, 4u };
    const uint8_t c2[4] = { 5u, 6u, 7u, 8u };

    printf("== T1 业务操作持久化 + 重启恢复 ==\n");
    env_reset();
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK); /* 首启动装演示 */
    CHECK(lock_access_card_count(&g_acc) == 4u);
    lock_access_admin_set_online(&g_acc, 1);

    CHECK(lock_access_user_add(&g_acc, "张三", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add(&g_acc, "张三", &u2) == LOCK_ACCESS_OK); /* 允许重名 */
    CHECK(u1 != u2);
    CHECK(lock_access_card_add(&g_acc, c1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c2, 4u, u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 7u, u1) == LOCK_ACCESS_OK);

    memset(&snap, 0, sizeof(snap));
    snap.peek_enabled = 1u;
    snap_add(&snap, "t0000000000000001", 4102444800u, 2u, 2u, 0x40u);
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);
    CHECK(lock_access_event_cursor_set(&g_acc, 0x123456789ULL) == LOCK_ACCESS_OK);

    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);

    /* 重启：同一介质重新初始化 */
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_count(&g_acc) == 2u);
    CHECK(lock_access_user_exists(&g_acc, u1) == 1 && lock_access_user_exists(&g_acc, u2) == 1);
    {
        uint32_t g = 0u;
        CHECK(lock_access_card_lookup(&g_acc, c1, 4u, &g) == 1 && g == u1);
        CHECK(lock_access_card_lookup(&g_acc, c2, 4u, &g) == 1 && g == u2);
        CHECK(lock_access_fp_lookup(&g_acc, 7u, &g) == 1 && g == u1);
    }
    CHECK(lock_access_policy_peek(&g_acc) == 1);                 /* 防窥开关恢复 */
    CHECK(lock_access_temp_left_get(&g_acc, "t0000000000000001", &left) == 1 && left == 2u); /* 余量恢复 */
    CHECK(lock_access_event_cursor(&g_acc) == 0x123456789ULL);   /* 64 位游标恢复 */
    CHECK(lock_access_pin_is_set(&g_acc) == 1);                  /* 演示默认 PIN 也持久 */
    CHECK(lock_access_admin_is_online(&g_acc) == 0);             /* 登录态不落盘 */
}

/* ================================================================== */
/* T2 撤销通行（事务式）+ 重启后不复活                                 */
/* ================================================================== */
static void test_revoke_persist(void)
{
    uint32_t u1 = 0u, u2 = 0u;
    uint16_t removed = 0u;
    int pin_reset = 0;
    uint32_t bl = 0u;
    const uint8_t c1[4] = { 0x11u, 0x22u, 0x33u, 0x44u };
    const uint8_t c2[4] = { 0x55u, 0x66u, 0x77u, 0x88u };

    printf("== T2 事务式撤销 + 重启不复活 ==\n");
    env_reset();
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "李四", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add(&g_acc, "王五", &u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c2, 4u, u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 9u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK); /* 提交 S1 */

    CHECK(txn_begin(&g_acc, &bl) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_revoke(&g_acc, u1, &removed, &pin_reset) == LOCK_ACCESS_OK);
    CHECK(removed == 2u);                               /* 1 卡 + 1 指纹 */
    CHECK(txn_commit(&g_acc, bl) == LOCK_ACCESS_OK);

    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK); /* 重启 */
    {
        uint32_t g = 0u;
        CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 0); /* 撤销的卡不复活 */
        CHECK(lock_access_fp_lookup(&g_acc, 9u, &g) == 0);      /* 撤销的指纹不复活 */
        CHECK(lock_access_card_authorize(&g_acc, c2, 4u) == 1); /* 他人不受影响 */
        CHECK(lock_access_user_exists(&g_acc, u2) == 1);
    }
}

/* ================================================================== */
/* T3 写失败（掉电）→ 拒绝且状态一致（无半提交）                        */
/* ================================================================== */
static void test_write_fail_consistent(void)
{
    uint32_t u1 = 0u;
    uint16_t removed = 0u;
    int pin_reset = 0;
    uint32_t bl = 0u;
    lock_access_rc_t rc;
    const uint8_t c1[4] = { 0xA1u, 0xA2u, 0xA3u, 0xA4u };

    printf("== T3 写失败拒绝且状态一致（事务回滚）==\n");
    env_reset();
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "赵六", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK); /* 提交 S1（含卡） */

    g_med.fail_write = 1;
    CHECK(txn_begin(&g_acc, &bl) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_revoke(&g_acc, u1, &removed, &pin_reset) == LOCK_ACCESS_OK);
    rc = txn_commit(&g_acc, bl);
    CHECK(rc == LOCK_ACCESS_ERR_STORE);                 /* 落盘失败 → 拒绝 */
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 1); /* 内存已回滚，卡仍在 */
    g_med.fail_write = 0;

    /* 重启读 S1：与「撤销未成功」一致，不存在「内存删了、磁盘还在」的半提交。 */
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 1);
    CHECK(lock_access_user_exists(&g_acc, u1) == 1);
}

/* ================================================================== */
/* T4 介质损坏一律拒绝，不静默装载默认权限 / 不回退旧权限              */
/* ================================================================== */
static void test_corrupt_no_default(void)
{
    uint8_t good[LOCK_STORE_MEDIUM_MAX];
    uint32_t good_len = 0u;
    uint32_t u1 = 0u;
    const uint8_t c1[4] = { 0xB1u, 0xB2u, 0xB3u, 0xB4u };
    uint32_t i;

    printf("== T4 介质损坏不静默装载默认权限 ==\n");
    env_reset();
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "损坏样本", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK); /* 生成一份合法帧 */
    memcpy(good, g_med.med, sizeof(good));
    good_len = g_med.len;

    for (i = 0u; i < 7u; i++)
    {
        /* 每种损坏前恢复合法帧，仅施加一种损伤 */
        memcpy(g_med.med, good, sizeof(good));
        g_med.len = good_len;
        g_med.present = 1;
        g_med.force_read_err = 0;

        switch (i)
        {
        case 0u: g_med.med[0] ^= 0xFFu; break;                 /* magic 损坏 */
        case 1u: g_med.med[12] ^= 0xFFu; break;                /* CRC 损坏 */
        case 2u: if (good_len > LOCK_STORE_FRAME_HEADER) { g_med.med[LOCK_STORE_FRAME_HEADER] ^= 0xFFu; } break; /* payload bit-flip 未更新 CRC */
        case 3u: g_med.len = (good_len > 5u) ? (good_len - 5u) : good_len; break; /* 尾部截断 */
        case 4u: g_med.med[8] = (uint8_t)(g_med.med[8] + 7u); break; /* payload_len 与实际不符 */
        case 5u: memset(g_med.med, 0xAA, sizeof(g_med.med)); g_med.len = 100u; break; /* 全垃圾 */
        default: g_med.force_read_err = 1; break;              /* 读总线错误 */
        }

        /* 关键断言：读失败（不是 OK），且未装载演示（无 4 张演示卡、无默认 PIN）。 */
        CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_ERR_STORE);
        CHECK(lock_access_card_count(&g_acc) == 0u);
        CHECK(lock_access_pin_is_set(&g_acc) == 0);
    }

    /* 短于帧头（截断到只剩几字节）同样拒绝，不当首次。 */
    memcpy(g_med.med, good, sizeof(good));
    g_med.len = 8u;
    g_med.present = 1;
    g_med.force_read_err = 0;
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u && lock_access_pin_is_set(&g_acc) == 0);
}

/* ================================================================== */
/* T5 空白介质（首启动）才装演示默认；与损坏区分                       */
/* ================================================================== */
static void test_blank_installs_demo(void)
{
    printf("== T5 空白介质=首启动装演示（与损坏区分）==\n");
    env_reset();
    CHECK(g_med.present == 0);
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_count(&g_acc) == 4u);  /* 演示 4 卡 */
    CHECK(lock_access_pin_is_set(&g_acc) == 1);   /* 演示默认 PIN */

    /* 写过后再清零（present=1,len=0）属于「有内容但损坏」，不得当首次。 */
    g_med.present = 1;
    g_med.len = 0u;
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u && lock_access_pin_is_set(&g_acc) == 0);
}

/* ================================================================== */
/* T6 容量/缓冲越界一律拒绝（不写未知区域）                            */
/* ================================================================== */
static void test_bounds_guard(void)
{
    uint32_t u1 = 0u;
    char small[16];
    uint32_t n = 0u;

    printf("== T6 容量/缓冲越界保护 ==\n");
    /* 介质容量小于快照帧 → 写失败拒绝，介质保持空白（未越界写入）。 */
    env_reset();
    env_bind(32u); /* 人为把介质容量设为 32 字节（< 演示帧） */
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK); /* read 返回空白 → 装演示 */
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "越界", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE); /* 帧 > 容量 → 拒绝 */
    CHECK(g_med.present == 0);                                 /* 未写入任何字节 */

    /* 序列化缓冲不足 → ERR_ARG（不越界、不静默截断返回成功）。 */
    env_reset();
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK);
    CHECK(lock_access_serialize(&g_acc, small, (uint32_t)sizeof(small), &n) == LOCK_ACCESS_ERR_ARG);
}

/* ================================================================== */
/* T7 后端可用性：持久模式显式错误 / 显式演示 / 断开 / 恢复            */
/* （独立复验整改：flush 在持久模式后端缺失时不得假成功）               */
/* ================================================================== */
typedef struct
{
    char data[LOCK_ACCESS_SNAPSHOT_MAX];
    uint32_t dlen;
    int exist;
    int fail_write;
} sbe_t;

static int sbe_read(void *ctx, char *buf, uint32_t cap, uint32_t *out_len)
{
    sbe_t *m = (sbe_t *)ctx;
    uint32_t n;

    if ((m == NULL) || (buf == NULL) || (cap < 2u)) { return LOCK_ACCESS_STORE_ERR; }
    if (m->exist == 0) { return LOCK_ACCESS_STORE_NOTFOUND; }
    n = m->dlen;
    if (n >= cap) { n = cap - 1u; }
    memcpy(buf, m->data, n);
    buf[n] = '\0';
    if (out_len != NULL) { *out_len = n; }
    return LOCK_ACCESS_STORE_OK;
}

static int sbe_write(void *ctx, const char *buf, uint32_t len)
{
    sbe_t *m = (sbe_t *)ctx;

    if ((m == NULL) || (buf == NULL)) { return -1; }
    if (m->fail_write != 0) { return -1; }
    if ((size_t)len >= sizeof(m->data)) { return -1; }
    memcpy(m->data, buf, len);
    m->dlen = len;
    m->data[len] = '\0';
    m->exist = 1;
    return 0;
}

static void test_backend_availability(void)
{
    static sbe_t fs;
    lock_access_store_t be;
    lock_access_policy_snapshot_t snap;
    uint8_t left = 0u;

    printf("== T7 后端可用性：持久模式显式错误 / 演示 / 断开 / 恢复 ==\n");

    /* 7.1 显式无后端（store==NULL）= 内存演示：flush 返回 OK（保留），persistent_mode=0。 */
    CHECK(lock_access_init(&g_acc, NULL) == LOCK_ACCESS_OK);
    CHECK(lock_access_persistent_mode(&g_acc) == 0);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);

    /* 7.2 持久后端缺 read：init 不静默装演示，返回 ERR_STORE。 */
    memset(&fs, 0, sizeof(fs));
    be.read = NULL;
    be.write = sbe_write;
    be.ctx = &fs;
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u && lock_access_pin_is_set(&g_acc) == 0);

    /* 7.3 持久后端缺 write：init OK（首启装演示），但 flush 必须 ERR_STORE 不假成功。 */
    memset(&fs, 0, sizeof(fs));
    be.read = sbe_read;
    be.write = NULL;
    be.ctx = &fs;
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_persistent_mode(&g_acc) == 1);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);

    /* 7.4 正常持久后端：建一次码 → 断开 acc.store → flush/核销均显式失败且不扣次 →
     *     恢复（重启）后同一码只授权一次、不会两次授权。 */
    memset(&fs, 0, sizeof(fs));
    be.read = sbe_read;
    be.write = sbe_write;
    be.ctx = &fs;
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    memset(&snap, 0, sizeof(snap));
    snap_add(&snap, "t00000000000000aa", 4102444800u, 1u, 1u, 0x11u); /* 一次码 left=1 */
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    g_acc.store = NULL;                                  /* 模拟 01 探针：断开后端（persistent 仍为 1） */
    CHECK(lock_access_persistent_mode(&g_acc) == 1);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE); /* 不再假成功 */
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000aa", 1u, 0u) == LOCK_ACCESS_ERR_STORE);
    left = 9u;
    CHECK(lock_access_temp_left_get(&g_acc, "t00000000000000aa", &left) == 1 && left == 1u); /* 未扣 */
    /* 恢复：重新用原后端 init（模拟重启）；一次码仍可用且只扣一次。 */
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000aa", 1u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    CHECK(lock_access_temp_left_get(&g_acc, "t00000000000000aa", &left) == 0); /* 已耗尽移除：不能二次授权 */

    /* 7.5 写失败（fail_write）→ 持久化拒绝、单条回滚未扣；恢复后落盘生效。 */
    memset(&fs, 0, sizeof(fs));
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    memset(&snap, 0, sizeof(snap));
    snap_add(&snap, "t00000000000000bb", 4102444800u, 2u, 2u, 0x22u);
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);
    fs.fail_write = 1;
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000bb", 2u, 1u) == LOCK_ACCESS_ERR_STORE);
    left = 9u;
    CHECK(lock_access_temp_left_get(&g_acc, "t00000000000000bb", &left) == 1 && left == 2u); /* 回滚未扣 */
    fs.fail_write = 0;
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000bb", 2u, 1u) == LOCK_ACCESS_OK);
    CHECK(lock_access_init(&g_acc, &be) == LOCK_ACCESS_OK);
    left = 9u;
    CHECK(lock_access_temp_left_get(&g_acc, "t00000000000000bb", &left) == 1 && left == 1u); /* 落盘生效 */
}

/* ================================================================== */
static int run_all(void)
{
    test_crc_vector();
    test_persist_ops();
    test_revoke_persist();
    test_write_fail_consistent();
    test_corrupt_no_default();
    test_blank_installs_demo();
    test_bounds_guard();
    test_backend_availability();
    printf("test_lock_access_fault: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}

int main(void)
{
    return run_all();
}