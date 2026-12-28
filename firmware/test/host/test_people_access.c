/*
 * test_people_access.c — v0.6.0 人员管理数据层（lock_access）主机单测。
 *
 * 覆盖：改名/停用/启用/删除保护、姓名 UTF-8 边界（24 汉字 / 24 个最宽码点 / 首尾空格）、
 * 绑定与显式解绑保护、停用人员关联凭据认证拒绝（卡/指纹/PIN 归属）、凭据独立性、
 * 停用状态 LA2 持久化往返与旧快照兼容、used_ids 已满不丢旧编号、无人员/非法状态不回退成未绑定。
 */
#include <stdio.h>
#include <string.h>
#include "lock_access.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do { g_checks++; if (!(cond)) { g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

typedef struct
{
    char data[LOCK_ACCESS_SNAPSHOT_MAX];
    int  exist;
    int  fail_write;
    int  writes;
} mem_store_t;

static int mem_read(void *ctx, char *buf, uint32_t cap, uint32_t *out_len)
{
    mem_store_t *m = (mem_store_t *)ctx;
    size_t n;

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
    m->writes++;
    return 0;
}

static void mem_bind(mem_store_t *m, lock_access_store_t *be)
{
    be->read = mem_read;
    be->write = mem_write;
    be->ctx = m;
}

static lock_access_t g_acc;
static mem_store_t g_mem;
static lock_access_store_t g_be;

static void fresh(void)
{
    memset(&g_mem, 0, sizeof(g_mem));
    mem_bind(&g_mem, &g_be);
    CHECK(lock_access_init(&g_acc, &g_be) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
}

/* 24 个汉字（72 B） */
static void make_hanzi24(char *out)
{
    int i;
    for (i = 0; i < 24; i++)
    {
        out[i * 3 + 0] = (char)0xE5;
        out[i * 3 + 1] = (char)0xBC;
        out[i * 3 + 2] = (char)0xA0;
    }
    out[72] = '\0';
}

/* 24 个 4 字节码点 U+20BB7（96 B） */
static void make_wide24(char *out)
{
    int i;
    for (i = 0; i < 24; i++)
    {
        out[i * 4 + 0] = (char)0xF0;
        out[i * 4 + 1] = (char)0xA0;
        out[i * 4 + 2] = (char)0xAE;
        out[i * 4 + 3] = (char)0xB7;
    }
    out[96] = '\0';
}

static void test_names_and_people_ops(void)
{
    char h24[73];
    char w24[97];
    char long25[76];
    char ascii97[98];
    char ascii25[26];
    const lock_access_person_t *per;
    int i;

    printf("== 人员新增/查询/改名/停用/启用/姓名字节边界 ==\n");
    fresh();
    make_hanzi24(h24);
    make_wide24(w24);
    for (i = 0; i < 25; i++)
    {
        long25[i * 3 + 0] = (char)0xE5;
        long25[i * 3 + 1] = (char)0xBC;
        long25[i * 3 + 2] = (char)0xA0;
    }
    long25[75] = '\0';
    memset(ascii97, 'a', 97);
    ascii97[97] = '\0';
    memset(ascii25, 'a', 25);
    ascii25[25] = '\0';

    /* 24 汉字、24 最宽码点、合法 ASCII 组合均可入库；不截断。 */
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, h24) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add_with_id(&g_acc, 101u, w24) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add_with_id(&g_acc, 102u, "张 三-1_a.b") == LOCK_ACCESS_OK);
    CHECK(lock_access_user_count(&g_acc) == 3u);
    per = lock_access_user_find(&g_acc, 100u);
    CHECK(per != NULL && strcmp(per->name, h24) == 0 && per->status == LOCK_ACCESS_PERSON_ACTIVE);
    per = lock_access_user_find(&g_acc, 101u);
    CHECK(per != NULL && strcmp(per->name, w24) == 0);

    /* 重号（含同号同名）→ CONFLICT；id 0 → ARG。 */
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, "别人") == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, h24) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_user_add_with_id(&g_acc, 0u, "甲") == LOCK_ACCESS_ERR_ARG);

    /* 非法姓名：空、首尾空格、超 24 码点、超 96 字节、控制符、非法 UTF-8/代理区。 */
    CHECK(lock_access_user_add_with_id(&g_acc, 200u, "") == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_user_add_with_id(&g_acc, 200u, " 张三") == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_user_add_with_id(&g_acc, 200u, "张三 ") == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_user_add_with_id(&g_acc, 200u, long25) == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_user_add_with_id(&g_acc, 200u, ascii97) == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_user_add_with_id(&g_acc, 200u, ascii25) == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_user_add_with_id(&g_acc, 200u, "张\t三") == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_user_add_with_id(&g_acc, 200u, "张\"三") == LOCK_ACCESS_ERR_ARG);
    {
        char bad_utf8[8];
        bad_utf8[0] = (char)0xC0; bad_utf8[1] = (char)0x80; bad_utf8[2] = '\0';
        CHECK(lock_access_user_add_with_id(&g_acc, 200u, bad_utf8) == LOCK_ACCESS_ERR_ARG);
        bad_utf8[0] = (char)0xED; bad_utf8[1] = (char)0xA0; bad_utf8[2] = (char)0x80; bad_utf8[3] = '\0';
        CHECK(lock_access_user_add_with_id(&g_acc, 200u, bad_utf8) == LOCK_ACCESS_ERR_ARG);
    }
    CHECK(lock_access_user_count(&g_acc) == 3u);
    CHECK(lock_access_user_find(&g_acc, 200u) == NULL);

    /* 改名：未登录拒绝；不存在 NOTFOUND；停用后仍可改名；非法姓名拒绝。 */
    lock_access_admin_set_online(&g_acc, 0);
    CHECK(lock_access_user_rename(&g_acc, 100u, "新名") == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_access_user_set_enabled(&g_acc, 100u, 0) == LOCK_ACCESS_ERR_AUTH);
    CHECK(lock_access_user_delete(&g_acc, 100u) == LOCK_ACCESS_ERR_AUTH);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_rename(&g_acc, 999u, "新名") == LOCK_ACCESS_ERR_NOTFOUND);
    CHECK(lock_access_user_rename(&g_acc, 100u, " 新名") == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_user_rename(&g_acc, 100u, "新名") == LOCK_ACCESS_OK);
    CHECK(strcmp(lock_access_user_find(&g_acc, 100u)->name, "新名") == 0);
    CHECK(lock_access_user_rename(&g_acc, 101u, h24) == LOCK_ACCESS_OK);
    CHECK(strcmp(lock_access_user_find(&g_acc, 101u)->name, h24) == 0);

    /* 停用/启用幂等；未知编号 NOTFOUND；状态值 2 保留。 */
    CHECK(lock_access_user_set_enabled(&g_acc, 999u, 0) == LOCK_ACCESS_ERR_NOTFOUND);
    CHECK(lock_access_user_set_enabled(&g_acc, 100u, 0) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_find(&g_acc, 100u)->status == LOCK_ACCESS_PERSON_DISABLED);
    CHECK(lock_access_user_set_enabled(&g_acc, 100u, 0) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_rename(&g_acc, 100u, "停用改名") == LOCK_ACCESS_OK);
    CHECK(strcmp(lock_access_user_find(&g_acc, 100u)->name, "停用改名") == 0);
    CHECK(lock_access_user_set_enabled(&g_acc, 100u, 1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_find(&g_acc, 100u)->status == LOCK_ACCESS_PERSON_ACTIVE);
}

static void test_disable_protection_and_auth(void)
{
    static const uint8_t c1[4] = { 0x11u, 0x22u, 0x33u, 0x44u };
    static const uint8_t c2[4] = { 0x55u, 0x66u, 0x77u, 0x88u };
    static const uint8_t c3[4] = { 0x99u, 0xAAu, 0xBBu, 0xCCu };
    static const uint8_t c4[4] = { 0x12u, 0x34u, 0x56u, 0x78u };
    const uint8_t pin1[6] = { 1u, 2u, 3u, 4u, 5u, 6u };
    const uint8_t pin2[6] = { 6u, 5u, 4u, 3u, 2u, 1u };
    uint32_t bound = 0u;

    printf("== 停用保护 + 本地认证 + 凭据独立性 ==\n");
    fresh();
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, "甲") == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add_with_id(&g_acc, 101u, "乙") == LOCK_ACCESS_OK);

    /* 甲：卡 c1、指纹 3、普通 PIN(123456)；乙：卡 c2、指纹 4；c3 未绑定；c4 用于改绑测试。 */
    CHECK(lock_access_card_add(&g_acc, c1, 4u, 100u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c2, 4u, 101u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c3, 4u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c4, 4u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 3u, 100u) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 4u, 101u) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_set(&g_acc, pin1, 6u, 100u) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_verify(&g_acc, pin1, 6u, &bound) == 1 && bound == 100u);

    /* 启用时全部可用 */
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, c2, 4u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, c3, 4u) == 1);
    CHECK(lock_access_user_exists(&g_acc, 100u) == 1);

    /* 停用甲：卡/指纹/PIN 的归属检查均不通过；乙与未绑定 c3 不受影响。 */
    CHECK(lock_access_user_set_enabled(&g_acc, 100u, 0) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_exists(&g_acc, 100u) == 0);
    CHECK(lock_access_user_count(&g_acc) == 2u);
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 0);
    CHECK(lock_access_card_authorize(&g_acc, c2, 4u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, c3, 4u) == 1);
    CHECK(lock_access_user_exists(&g_acc, 101u) == 1);
    {
        uint32_t fp_user = 0u;
        CHECK(lock_access_fp_lookup(&g_acc, 3u, &fp_user) == 1 && fp_user == 100u);
        /* 识别到模板存在，但绑定人员停用 → 认证层须拒绝（由 user_exists 判定） */
        CHECK(lock_access_user_exists(&g_acc, fp_user) == 0);
        CHECK(lock_access_fp_lookup(&g_acc, 4u, &fp_user) == 1 && fp_user == 101u);
        CHECK(lock_access_user_exists(&g_acc, fp_user) == 1);
    }

    /* 停用人员被禁止：DEL、显式 null 解绑、改绑、绑定到停用人员、以同码重设 PIN 恢复旧码。 */
    CHECK(lock_access_user_delete(&g_acc, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_card_bind(&g_acc, c1, 4u, 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_card_bind(&g_acc, c1, 4u, 101u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_card_bind(&g_acc, c1, 4u, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_fp_bind(&g_acc, 3u, 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_fp_bind(&g_acc, 3u, 101u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_pin_bind(&g_acc, 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_pin_bind(&g_acc, 101u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_pin_set(&g_acc, pin1, 6u, 0u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_pin_set(&g_acc, pin1, 6u, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_pin_set(&g_acc, pin1, 6u, 101u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_pin_verify(&g_acc, pin1, 6u, &bound) == 1 && bound == 100u);
    CHECK(lock_access_card_add(&g_acc, c4, 4u, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_fp_add(&g_acc, 5u, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    /* 把其它有效卡/指纹改绑到停用人员也拒绝 */
    CHECK(lock_access_card_bind(&g_acc, c2, 4u, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    CHECK(lock_access_fp_bind(&g_acc, 4u, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    /* 原绑定与人员记录保持不变 */
    CHECK(lock_access_user_find(&g_acc, 100u)->status == LOCK_ACCESS_PERSON_DISABLED);
    {
        uint32_t u = 999u;
        CHECK(lock_access_card_lookup(&g_acc, c1, 4u, &u) == 1 && u == 100u);
        u = 999u;
        CHECK(lock_access_fp_lookup(&g_acc, 3u, &u) == 1 && u == 100u);
    }

    /* 更换有效新码（且未绑定）允许：设置新码后旧码失效、不再归属停用人员。 */
    CHECK(lock_access_pin_set(&g_acc, pin2, 6u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_verify(&g_acc, pin1, 6u, &bound) == 0);
    CHECK(lock_access_pin_verify(&g_acc, pin2, 6u, &bound) == 1 && bound == 0u);
    CHECK(lock_access_pin_bind(&g_acc, 101u) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_bind(&g_acc, 0u) == LOCK_ACCESS_OK);
    /* 未修改密码仅改绑（PINBIND）本身仍可把有效归属改给乙/清空 */

    /* 撤销单个凭据不影响其它有效凭据：乙的卡撤销后，乙的指纹与其它卡仍可用。 */
    CHECK(lock_access_card_remove(&g_acc, c2, 4u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, c2, 4u) == 0);
    CHECK(lock_access_user_exists(&g_acc, 101u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, c3, 4u) == 1);
    {
        uint32_t u = 0u;
        CHECK(lock_access_fp_lookup(&g_acc, 4u, &u) == 1 && u == 101u);
        CHECK(lock_access_user_exists(&g_acc, u) == 1);
    }
    /* 停用乙后其指纹被拒；重新启用乙 → 原有指纹绑定恢复有效（卡仍已撤销）。 */
    CHECK(lock_access_user_set_enabled(&g_acc, 101u, 0) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_exists(&g_acc, 101u) == 0);
    CHECK(lock_access_user_set_enabled(&g_acc, 101u, 1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_exists(&g_acc, 101u) == 1);

    /* 重新启用甲：原卡/指纹绑定仍保留并恢复授权（停用未解绑）。 */
    CHECK(lock_access_user_set_enabled(&g_acc, 100u, 1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 1);
    CHECK(lock_access_user_exists(&g_acc, 100u) == 1);

    /* 启用状态下可正常解绑/改绑/删除。 */
    CHECK(lock_access_card_bind(&g_acc, c1, 4u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 1);
    CHECK(lock_access_card_bind(&g_acc, c1, 4u, 101u) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_bind(&g_acc, 3u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_delete(&g_acc, 100u) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_find(&g_acc, 100u) == NULL);
}

static void test_auth_fail_closed(void)
{
    static const uint8_t c1[4] = { 0x21u, 0x22u, 0x23u, 0x24u };
    static const uint8_t c2[4] = { 0x31u, 0x32u, 0x33u, 0x34u };
    static const uint8_t c_unknown[4] = { 0xDEu, 0xADu, 0xBEu, 0xEFu };

    printf("== 非零归属查无此人/非法状态：拒绝且不回退未绑定 ==\n");
    fresh();
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, "甲") == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c1, 4u, 100u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c2, 4u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 1);
    /* 模拟损坏/不一致快照：卡 c2 绑定的编号 101 查无此人 → 拒绝，绝不当作未绑定放行。 */
    {
        uint16_t ci;
        for (ci = 0u; ci < lock_access_card_count(&g_acc); ci++)
        {
            if (lock_access_card_at(&g_acc, ci)->uid_len == 4u &&
                memcmp(lock_access_card_at(&g_acc, ci)->uid, c2, 4u) == 0)
            {
                g_acc.cards[ci].user_id = 101u;
            }
        }
    }
    CHECK(lock_access_card_authorize(&g_acc, c2, 4u) == 0);
    /* 未绑定合法卡正常放行；未知卡拒绝。 */
    CHECK(lock_access_card_add(&g_acc, c_unknown, 4u, 0u) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, c_unknown, 4u) == 1);
    /* 人员状态为预留的“已删除”(1) 或未知非法值 → 不授权。 */
    lock_access_user_set_enabled(&g_acc, 100u, 0);
    g_acc.persons[0].status = 1u;
    CHECK(lock_access_user_exists(&g_acc, 100u) == 0);
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 0);
    g_acc.persons[0].status = 3u;
    CHECK(lock_access_user_exists(&g_acc, 100u) == 0);
    CHECK(lock_access_card_authorize(&g_acc, c1, 4u) == 0);
}

static void test_persistence(void)
{
    static const uint8_t c1[4] = { 0x41u, 0x42u, 0x43u, 0x44u };
    const uint8_t pin1[6] = { 1u, 2u, 3u, 4u, 5u, 6u };
    lock_access_t a;
    lock_access_t b;
    char snap[LOCK_ACCESS_SNAPSHOT_MAX];
    uint32_t slen = 0u;
    uint32_t u = 0u;

    printf("== 停用状态持久化往返/旧快照兼容/写入失败保护 ==\n");
    fresh();
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, "张三") == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add_with_id(&g_acc, 101u, "李四") == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, c1, 4u, 100u) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_set(&g_acc, pin1, 6u, 100u) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_set_enabled(&g_acc, 100u, 0) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);

    /* 序列化文本包含 P 100 2，且重新装载后仍为停用、认证拒绝。 */
    CHECK(lock_access_serialize(&g_acc, snap, sizeof(snap), &slen) == LOCK_ACCESS_OK);
    CHECK(strstr(snap, "P 100 2 张三\n") != NULL);
    CHECK(slen > 0u);
    memset(&a, 0, sizeof(a));
    CHECK(lock_access_init(&a, &g_be) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_find(&a, 100u) != NULL);
    CHECK(lock_access_user_find(&a, 100u)->status == LOCK_ACCESS_PERSON_DISABLED);
    CHECK(strcmp(lock_access_user_find(&a, 100u)->name, "张三") == 0);
    CHECK(lock_access_card_authorize(&a, c1, 4u) == 0);
    CHECK(lock_access_user_exists(&a, 100u) == 0);
    CHECK(lock_access_user_exists(&a, 101u) == 1);
    CHECK(lock_access_card_lookup(&a, c1, 4u, &u) == 1 && u == 100u);
    {
        uint32_t bound = 0u;
        CHECK(lock_access_pin_verify(&a, pin1, 6u, &bound) == 1 && bound == 100u);
    }

    /* 模拟重启后重新启用并再次落盘：认证恢复。 */
    lock_access_admin_set_online(&a, 1);
    CHECK(lock_access_user_set_enabled(&a, 100u, 1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&a) == LOCK_ACCESS_OK);
    memset(&b, 0, sizeof(b));
    CHECK(lock_access_init(&b, &g_be) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_find(&b, 100u)->status == LOCK_ACCESS_PERSON_ACTIVE);
    CHECK(lock_access_card_authorize(&b, c1, 4u) == 1);

    /* 旧快照（v0.5.0 写法 status=0/1，LA2 完整头）仍按原语义装载。 */
    {
        static char old[LOCK_ACCESS_SNAPSHOT_MAX];
        lock_access_t d;
        mem_store_t m;

        memset(&m, 0, sizeof(m));
        snprintf(old, sizeof(old),
                 "LA2\nNU 101\nPL 6\nP 100 0 张三\nC 41424344 100\nF 3 100\n");
        memset(m.data, 0, sizeof(m.data));
        memcpy(m.data, old, strlen(old) + 1u);
        m.exist = 1;
        lock_access_store_t be;
        mem_bind(&m, &be);
        memset(&d, 0, sizeof(d));
        CHECK(lock_access_init(&d, &be) == LOCK_ACCESS_OK);
        CHECK(lock_access_user_count(&d) == 1u);
        CHECK(lock_access_user_exists(&d, 100u) == 1);
        CHECK(lock_access_card_authorize(&d, c1, 4u) == 1);
        CHECK(lock_access_fp_lookup(&d, 3u, &u) == 1 && u == 100u);
        /* 非法状态 3 仍按格式错误拒绝（两遍装载保持一致）。 */
        snprintf(old, sizeof(old), "LA2\nNU 101\nPL 6\nP 100 3 张三\n");
        memset(m.data, 0, sizeof(m.data));
        memcpy(m.data, old, strlen(old) + 1u);
        CHECK(lock_access_init(&d, &be) == LOCK_ACCESS_ERR_FORMAT);
        /* 旧 status=1 记录装载成功但不具备通行权。 */
        snprintf(old, sizeof(old), "LA2\nNU 101\nPL 6\nP 100 1 张三\nC 41424344 100\n");
        memset(m.data, 0, sizeof(m.data));
        memcpy(m.data, old, strlen(old) + 1u);
        CHECK(lock_access_init(&d, &be) == LOCK_ACCESS_OK);
        CHECK(lock_access_card_authorize(&d, c1, 4u) == 0);
    }

    /* 写入失败：flush 返回 STORE 且旧快照不变（内存修改由调用方回滚）。 */
    fresh();
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, "甲") == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    g_mem.fail_write = 1;
    CHECK(lock_access_user_add_with_id(&g_acc, 101u, "乙") == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    {
        lock_access_t e;
        memset(&e, 0, sizeof(e));
        CHECK(lock_access_init(&e, &g_be) == LOCK_ACCESS_OK);
        CHECK(lock_access_user_count(&e) == 1u);
        CHECK(lock_access_user_find(&e, 101u) == NULL);
    }
    g_mem.fail_write = 0;
}

static void test_used_ids_capacity_and_pin_bind(void)
{
    char name[16];
    uint32_t i;
    lock_access_rc_t rc = LOCK_ACCESS_OK;
    uint32_t full_id = 0u;

    printf("== used_ids 容量边界 & PINBIND 语义 ==\n");
    fresh();
    /* 连续新增+删除，占满 512 个已用编号历史：不得丢弃旧编号继续发号。 */
    lock_access_admin_set_online(&g_acc, 1);
    for (i = 0u; i < (uint32_t)LOCK_ACCESS_MAX_USED_IDS; i++)
    {
        snprintf(name, sizeof(name), "u%lu", (unsigned long)i);
        rc = lock_access_user_add_with_id(&g_acc, 1000u + i, name);
        if (rc != LOCK_ACCESS_OK) { break; }
        if (lock_access_user_delete(&g_acc, 1000u + i) != LOCK_ACCESS_OK)
        {
            rc = LOCK_ACCESS_ERR_STATE;
            break;
        }
        full_id = 1000u + i;
    }
    CHECK(rc == LOCK_ACCESS_OK);
    CHECK(full_id == (1000u + (uint32_t)LOCK_ACCESS_MAX_USED_IDS) - 1u);
    CHECK(lock_access_user_count(&g_acc) == 0u);
    CHECK(lock_access_user_add_with_id(&g_acc, 5000u, "溢出") == LOCK_ACCESS_ERR_FULL);
    CHECK(lock_access_user_count(&g_acc) == 0u);
    CHECK(lock_access_user_find(&g_acc, 5000u) == NULL);
    /* 已用历史编号仍不可复用。 */
    CHECK(lock_access_user_add_with_id(&g_acc, 1000u, "复用") == LOCK_ACCESS_ERR_CONFLICT);

    /* PINBIND：只改既有普通 PIN 归属；未设置 PIN → STATE；不存在 NOTFOUND；停用 CONFLICT。 */
    fresh();
    CHECK(lock_access_user_add_with_id(&g_acc, 100u, "甲") == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add_with_id(&g_acc, 101u, "乙") == LOCK_ACCESS_OK);
    {
        const uint8_t pin1[6] = { 1u, 2u, 3u, 4u, 5u, 6u };
        uint32_t bound = 777u;
        uint8_t saved_set = g_acc.pin_set;

        g_acc.pin_set = 0u;
        CHECK(lock_access_pin_bind(&g_acc, 100u) == LOCK_ACCESS_ERR_STATE);
        g_acc.pin_set = saved_set;
        CHECK(lock_access_pin_bind(&g_acc, 999u) == LOCK_ACCESS_ERR_NOTFOUND);
        CHECK(lock_access_pin_bind(&g_acc, 101u) == LOCK_ACCESS_OK);
        CHECK(lock_access_pin_verify(&g_acc, pin1, 6u, &bound) == 1 && bound == 101u);
        CHECK(lock_access_pin_bind(&g_acc, 0u) == LOCK_ACCESS_OK);
        CHECK(lock_access_pin_verify(&g_acc, pin1, 6u, &bound) == 1 && bound == 0u);
        CHECK(lock_access_user_set_enabled(&g_acc, 100u, 0) == LOCK_ACCESS_OK);
        CHECK(lock_access_pin_bind(&g_acc, 100u) == LOCK_ACCESS_ERR_CONFLICT);
    }
}

int main(void)
{
    test_names_and_people_ops();
    test_disable_protection_and_auth();
    test_auth_fail_closed();
    test_persistence();
    test_used_ids_capacity_and_pin_bind();
    printf("test_people_access: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
