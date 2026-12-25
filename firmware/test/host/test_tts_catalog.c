/*
 * test_tts_catalog.c — TTS 固定提示目录与 GBK 载荷结构校验主机单测（纯 C）。
 * 覆盖：首条向量“大家好”= B4 F3 BC D2 BA C3、合法 GBK/ASCII、NULL、空串、
 *       420 边界与 421 超长、残缺双字节、非法前导/尾字节、未知 ID、目录完整性。
 * 校验期望值来自 docs/17 P0-1 与 GBK 结构定义，不取自实现输出。
 */
#include <stdio.h>
#include <stdint.h>
#include "tts_catalog.h"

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

/* 首条向量与“大家好”一致：B4 F3 BC D2 BA C3。 */
static void test_hello_vector(void)
{
    static const uint8_t hello[] = { 0xB4, 0xF3, 0xBC, 0xD2, 0xBA, 0xC3 };
    const tts_catalog_entry_t *e = tts_catalog_lookup((uint8_t)TTS_ID_HELLO);
    size_t i;

    CHECK(e != NULL);
    if (e != NULL)
    {
        CHECK(e->id == (uint8_t)TTS_ID_HELLO);
        CHECK(e->len == 6U);
        for (i = 0U; i < 6U; i++)
        {
            CHECK(e->payload[i] == hello[i]);
        }
        CHECK(tts_catalog_check_payload(e->payload, e->len) == TTS_PAYLOAD_OK);
    }
}

static void test_valid_payloads(void)
{
    static const uint8_t hello[] = { 0xB4, 0xF3, 0xBC, 0xD2, 0xBA, 0xC3 };
    static const uint8_t ascii[] = { 'A', 'B', 'C', '1', '2', '3' };
    static const uint8_t mixed[] = { 'A', 0xC7, 0xEB, 'B', 0xC3, 0xC5 };

    CHECK(tts_catalog_check_payload(hello, (uint16_t)sizeof(hello)) == TTS_PAYLOAD_OK);
    CHECK(tts_catalog_check_payload(ascii, (uint16_t)sizeof(ascii)) == TTS_PAYLOAD_OK);
    CHECK(tts_catalog_check_payload(mixed, (uint16_t)sizeof(mixed)) == TTS_PAYLOAD_OK);
    /* 单字节 0x7F 属于 ASCII 区，合法。 */
    {
        static const uint8_t del[] = { 0x7F };
        CHECK(tts_catalog_check_payload(del, 1U) == TTS_PAYLOAD_OK);
    }
}

static void test_null_and_empty(void)
{
    CHECK(tts_catalog_check_payload(NULL, 3U) == TTS_PAYLOAD_NULL);
    CHECK(tts_catalog_check_payload(NULL, 0U) == TTS_PAYLOAD_NULL);
    {
        static const uint8_t any[] = { 0x41 };
        CHECK(tts_catalog_check_payload(any, 0U) == TTS_PAYLOAD_EMPTY);
    }
}

static void test_length_boundary(void)
{
    uint8_t buf[TTS_CATALOG_MAX_PAYLOAD + 1U];
    uint16_t i;

    for (i = 0U; i <= (uint16_t)TTS_CATALOG_MAX_PAYLOAD; i++)
    {
        buf[i] = 'A'; /* 全 ASCII 单字节，结构合法 */
    }
    /* 恰 420 字节合法。 */
    CHECK(tts_catalog_check_payload(buf, (uint16_t)TTS_CATALOG_MAX_PAYLOAD) == TTS_PAYLOAD_OK);
    /* 421 字节超长，先于结构判定。 */
    CHECK(tts_catalog_check_payload(buf, (uint16_t)(TTS_CATALOG_MAX_PAYLOAD + 1U)) ==
          TTS_PAYLOAD_TOO_LONG);
}

static void test_truncated_double_byte(void)
{
    /* 单个前导字节：缺尾字节。 */
    {
        static const uint8_t t[] = { 0xB4 };
        CHECK(tts_catalog_check_payload(t, 1U) == TTS_PAYLOAD_TRUNCATED);
    }
    /* 一对完整 + 一个孤立前导。 */
    {
        static const uint8_t t[] = { 0xB4, 0xF3, 0xBC };
        CHECK(tts_catalog_check_payload(t, 3U) == TTS_PAYLOAD_TRUNCATED);
    }
    /* 另一个真实提示被截断在尾部：请输入密码去掉末尾字节。 */
    {
        static const uint8_t t[] = { 0xC7, 0xEB, 0xCA, 0xE4, 0xC8, 0xEB, 0xC3, 0xDC, 0xC2 };
        CHECK(tts_catalog_check_payload(t, (uint16_t)sizeof(t)) == TTS_PAYLOAD_TRUNCATED);
    }
}

static void test_bad_bytes(void)
{
    /* 非法前导：0x80、0xFF。 */
    {
        static const uint8_t t1[] = { 0x80 };
        static const uint8_t t2[] = { 0xFF };
        CHECK(tts_catalog_check_payload(t1, 1U) == TTS_PAYLOAD_BAD_BYTE);
        CHECK(tts_catalog_check_payload(t2, 1U) == TTS_PAYLOAD_BAD_BYTE);
    }
    /* 非法尾字节：0x7F 与 0x3F。 */
    {
        static const uint8_t t1[] = { 0xB4, 0x7F };
        static const uint8_t t2[] = { 0xB4, 0x3F };
        CHECK(tts_catalog_check_payload(t1, 2U) == TTS_PAYLOAD_BAD_BYTE);
        CHECK(tts_catalog_check_payload(t2, 2U) == TTS_PAYLOAD_BAD_BYTE);
    }
}

static void test_lookup_unknown(void)
{
    CHECK(tts_catalog_lookup((uint8_t)TTS_ID_NONE) == NULL);
    CHECK(tts_catalog_lookup(99U) == NULL);
    CHECK(tts_catalog_lookup((uint8_t)TTS_ID_LOCKED) != NULL);
    CHECK(tts_catalog_count() == (size_t)(TTS_ID_COUNT - 1));
}

/* 目录完整性：每条都结构合法、长度不超限、ID 只在 1..count 且不重复。 */
static void test_catalog_integrity(void)
{
    uint8_t seen[TTS_ID_COUNT];
    size_t i;
    uint8_t id;

    for (id = 0U; id < (uint8_t)TTS_ID_COUNT; id++)
    {
        seen[id] = 0U;
    }
    for (i = 1U; i < (size_t)TTS_ID_COUNT; i++)
    {
        const tts_catalog_entry_t *e = tts_catalog_lookup((uint8_t)i);
        CHECK(e != NULL);
        if (e != NULL)
        {
            CHECK(e->id == (uint8_t)i);
            CHECK(e->len > 0U);
            CHECK(e->len <= (uint16_t)TTS_CATALOG_MAX_PAYLOAD);
            CHECK(e->payload != NULL);
            CHECK(tts_catalog_check_payload(e->payload, e->len) == TTS_PAYLOAD_OK);
            CHECK(seen[i] == 0U); /* 无重复 */
            seen[i] = 1U;
        }
    }
}

int main(void)
{
    test_hello_vector();
    test_valid_payloads();
    test_null_and_empty();
    test_length_boundary();
    test_truncated_double_byte();
    test_bad_bytes();
    test_lookup_unknown();
    test_catalog_integrity();

    printf("test_tts_catalog: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
