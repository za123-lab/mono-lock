/*
 * test_lock_access_admin_cred.c — lock_access 管理员摘要持久化字段单测。
 *
 * 覆盖：AS/AH/AI/ASET 行序列化与反序列化、未登录写入被拒、长度/迭代非法被拒、
 * 旧快照（LA2 无 AS 行 / LA1）兼容（admin_set=0，回退编译期默认）。
 */
#include <stdio.h>
#include <string.h>
#include "lock_access.h"

static int g_checks;
static int g_failures;

#define CHECK(c) do { \
    g_checks++; \
    if (!(c)) { g_failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
} while (0)

static void fill(uint8_t *b, uint8_t v, size_t n)
{
    size_t i;
    for (i = 0u; i < n; i++) { b[i] = (uint8_t)(v + i); }
}

int main(void)
{
    lock_access_t acc;
    lock_access_t acc2;
    uint8_t salt[LOCK_ACCESS_ADMIN_SALT_LEN];
    uint8_t hash[LOCK_ACCESS_ADMIN_HASH_LEN];
    uint8_t osalt[LOCK_ACCESS_ADMIN_SALT_LEN];
    uint8_t ohash[LOCK_ACCESS_ADMIN_HASH_LEN];
    uint8_t sl = 0u;
    uint8_t hl = 0u;
    uint32_t it = 0u;
    int set = -1;
    char buf[4096];
    uint32_t len = 0u;
    lock_access_rc_t rc;

    fill(salt, 0x10u, sizeof(salt));
    fill(hash, 0x80u, sizeof(hash));

    /* 1) 纯内存演示：默认未持久化（admin_set=0）。 */
    CHECK(lock_access_init(&acc, NULL) == LOCK_ACCESS_OK);
    CHECK(lock_access_admin_cred_get(&acc, osalt, &sl, ohash, &hl, &it, &set) == LOCK_ACCESS_OK);
    CHECK(set == 0);

    /* 2) 未登录设置被拒（AUTH）。 */
    rc = lock_access_admin_cred_set(&acc, salt, (uint8_t)sizeof(salt), hash, (uint8_t)sizeof(hash), 10000u);
    CHECK(rc == LOCK_ACCESS_ERR_AUTH);

    /* 3) 登录后设置成功并可读回。 */
    lock_access_admin_set_online(&acc, 1);
    rc = lock_access_admin_cred_set(&acc, salt, (uint8_t)sizeof(salt), hash, (uint8_t)sizeof(hash), 10000u);
    CHECK(rc == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&acc, 0);
    set = -1;
    CHECK(lock_access_admin_cred_get(&acc, osalt, &sl, ohash, &hl, &it, &set) == LOCK_ACCESS_OK);
    CHECK(set == 1);
    CHECK(sl == (uint8_t)LOCK_ACCESS_ADMIN_SALT_LEN && hl == (uint8_t)LOCK_ACCESS_ADMIN_HASH_LEN);
    CHECK(it == 10000u);
    CHECK(memcmp(osalt, salt, sizeof(salt)) == 0 && memcmp(ohash, hash, sizeof(hash)) == 0);

    /* 4) 长度/迭代非法一律拒绝，不写盘。 */
    lock_access_admin_set_online(&acc, 1);
    CHECK(lock_access_admin_cred_set(&acc, salt, 15u, hash, 32u, 10000u) == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_admin_cred_set(&acc, salt, 16u, hash, 31u, 10000u) == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_admin_cred_set(&acc, salt, 16u, hash, 32u, 0u) == LOCK_ACCESS_ERR_ARG);
    CHECK(lock_access_admin_cred_set(&acc, salt, 16u, hash, 32u, 1000001u) == LOCK_ACCESS_ERR_ARG);
    lock_access_admin_set_online(&acc, 0);

    /* 5) 序列化含 AS/AH/AI/ASET，反序列化还原摘要。 */
    CHECK(lock_access_serialize(&acc, buf, (uint32_t)sizeof(buf), &len) == LOCK_ACCESS_OK);
    CHECK(strstr(buf, "ASET 1") != NULL);
    CHECK(strstr(buf, "AI 10000") != NULL);
    CHECK(strstr(buf, "AS ") != NULL && strstr(buf, "AH ") != NULL);
    memset(&acc2, 0, sizeof(acc2));
    CHECK(lock_access_deserialize(&acc2, buf, len) == LOCK_ACCESS_OK);
    set = -1;
    CHECK(lock_access_admin_cred_get(&acc2, osalt, &sl, ohash, &hl, &it, &set) == LOCK_ACCESS_OK);
    CHECK(set == 1 && it == 10000u && memcmp(ohash, hash, sizeof(hash)) == 0);

    /* 6) 旧 LA2 快照无 AS/AH/AI/ASET → admin_set=0（兼容读取，回退编译期默认）。 */
    {
        const char *legacy =
            "LA2\nNU 100\nPL 6\nPS 11223344\nPD 0000000000000000\nPSET 1\nPB 0\nPK 0\n";
        memset(&acc2, 0, sizeof(acc2));
        CHECK(lock_access_deserialize(&acc2, legacy, (uint32_t)strlen(legacy)) == LOCK_ACCESS_OK);
        set = -1;
        CHECK(lock_access_admin_cred_get(&acc2, osalt, &sl, ohash, &hl, &it, &set) == LOCK_ACCESS_OK);
        CHECK(set == 0);
    }

    /* 7) LA1 旧版本快照也兼容（admin 未持久化）。 */
    {
        const char *la1 =
            "LA1\nNU 100\nPS 11223344\nPD 0000000000000000\nPSET 1\nPB 0\nPK 0\n";
        memset(&acc2, 0, sizeof(acc2));
        CHECK(lock_access_deserialize(&acc2, la1, (uint32_t)strlen(la1)) == LOCK_ACCESS_OK);
        set = -1;
        CHECK(lock_access_admin_cred_get(&acc2, osalt, &sl, ohash, &hl, &it, &set) == LOCK_ACCESS_OK);
        CHECK(set == 0);
    }

    printf("test_lock_access_admin_cred: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}