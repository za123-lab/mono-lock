/*
 * test_lock_cred.c — 本地凭据比对主机单元测试（gcc，无 HAL/RTOS）。
 * 覆盖：默认 PIN 正确/错误/长度不符/NULL；四张登记卡命中/未登记卡/长度不符/NULL。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include "lock_cred.h"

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

static void test_pin(void)
{
    const uint8_t good[LOCK_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 6u };
    uint8_t bad[LOCK_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 7u };
    uint8_t short5[5] = { 1u, 2u, 3u, 4u, 5u };

    CHECK(lock_cred_pin_match(good, LOCK_PIN_LEN) == 1);
    CHECK(lock_cred_pin_match(bad, LOCK_PIN_LEN) == 0);
    CHECK(lock_cred_pin_match(short5, 5u) == 0);       /* 长度不符 */
    CHECK(lock_cred_pin_match(good, 5u) == 0);
    CHECK(lock_cred_pin_match(NULL, LOCK_PIN_LEN) == 0);
    /* 错误长度但内容相同前缀也不能误判 */
    CHECK(lock_cred_pin_match(good, (uint8_t)(LOCK_PIN_LEN + 1u)) == 0);
}

static void test_pin_variable_len(void)
{
    lock_cred_table_t t;
    const uint8_t pin12[12] = { 0u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 0u };
    const uint8_t pin12_bad[12] = { 0u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 1u };
    const uint8_t pin8[8] = { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u };
    uint8_t j;

    /* 12 位（含前导零）与 8 位凭据同时存在：按各自实际长度逐位匹配，前导零保留。 */
    lock_cred_table_init_empty(&t);
    for (j = 0u; j < 12u; j++) { t.pins[0].digits[j] = pin12[j]; }
    t.pins[0].len = 12u;
    t.pins[0].valid = 1u;
    for (j = 0u; j < 8u; j++) { t.pins[1].digits[j] = pin8[j]; }
    t.pins[1].len = 8u;
    t.pins[1].valid = 1u;
    t.pin_count = 2u;
    lock_cred_set_table(&t);
    CHECK(lock_cred_pin_match(pin12, 12u) == 1);
    CHECK(lock_cred_pin_match(pin12_bad, 12u) == 0);
    CHECK(lock_cred_pin_match(pin8, 8u) == 1);
    CHECK(lock_cred_pin_match(pin12, 8u) == 0);      /* 前缀 8 位不等于 8 位整码 */
    CHECK(lock_cred_pin_match(pin12, 6u) == 0);      /* 前六位不单独匹配 */
    CHECK(lock_cred_pin_match(pin12, 13u) == 0);     /* 超出上限拒绝 */
    CHECK(lock_cred_pin_match(pin12, 5u) == 0);      /* 低于下限拒绝 */
    /* 未设置长度的有效项不得误匹配。 */
    t.pins[1].len = 0u;
    lock_cred_set_table(&t);
    CHECK(lock_cred_pin_match(pin8, 8u) == 0);
    lock_cred_set_table(NULL);
}

static void test_card(void)
{
    const uint8_t a[4] = { 0x93u, 0x6Au, 0x65u, 0x16u };
    const uint8_t b[4] = { 0x53u, 0x3Au, 0x58u, 0x16u };
    const uint8_t c[4] = { 0x43u, 0x1Fu, 0x64u, 0x16u };
    const uint8_t d[4] = { 0x43u, 0xC0u, 0x56u, 0x16u };
    const uint8_t unknown[4] = { 0xDEu, 0xADu, 0xBEu, 0xEFu };
    const uint8_t seven[7] = { 0x04u, 0x93u, 0x6Au, 0x65u, 0x16u, 0x00u, 0x00u };

    CHECK(lock_cred_card_match(a, 4u) == 1);
    CHECK(lock_cred_card_match(b, 4u) == 1);
    CHECK(lock_cred_card_match(c, 4u) == 1);
    CHECK(lock_cred_card_match(d, 4u) == 1);
    CHECK(lock_cred_card_match(unknown, 4u) == 0); /* 未登记卡拒绝 */
    CHECK(lock_cred_card_match(a, 7u) == 0);       /* 非 4 字节一律拒绝 */
    CHECK(lock_cred_card_match(seven, 7u) == 0);
    CHECK(lock_cred_card_match(NULL, 4u) == 0);
    CHECK(lock_cred_card_match(a, 0u) == 0);
}

static void test_dynamic(void)
{
    lock_cred_table_t t;
    const uint8_t demo_pin[LOCK_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 6u };
    const uint8_t new_pin[LOCK_PIN_LEN]  = { 6u, 5u, 4u, 3u, 2u, 1u };
    const uint8_t card_a[4] = { 0x93u, 0x6Au, 0x65u, 0x16u };
    const uint8_t card_x[4] = { 0x11u, 0x22u, 0x33u, 0x44u };
    uint8_t j;

    /* 1) 注入空表：新配置无默认开锁权限（演示凭据全部失效） */
    lock_cred_table_init_empty(&t);
    lock_cred_set_table(&t);
    CHECK(lock_cred_pin_match(demo_pin, LOCK_PIN_LEN) == 0);
    CHECK(lock_cred_card_match(card_a, 4u) == 0);

    /* 2) 注入新 PIN + 新卡：仅新凭据生效，旧码/旧卡失效 */
    lock_cred_table_init_empty(&t);
    for (j = 0u; j < (uint8_t)LOCK_PIN_LEN; j++) { t.pins[0].digits[j] = new_pin[j]; }
    t.pins[0].len = (uint8_t)LOCK_PIN_LEN;
    t.pins[0].valid = 1u;
    t.pin_count = 1u;
    for (j = 0u; j < (uint8_t)LOCK_CARD_UID_LEN; j++) { t.cards[0].uid[j] = card_x[j]; }
    t.cards[0].valid = 1u;
    t.card_count = 1u;
    lock_cred_set_table(&t);
    CHECK(lock_cred_pin_match(new_pin, LOCK_PIN_LEN) == 1);   /* 新码成功 */
    CHECK(lock_cred_pin_match(demo_pin, LOCK_PIN_LEN) == 0);  /* 旧码失效 */
    CHECK(lock_cred_card_match(card_x, 4u) == 1);             /* 新卡成功 */
    CHECK(lock_cred_card_match(card_a, 4u) == 0);             /* 已删卡拒绝 */

    /* 3) 清除注入：回落演示初始配置 */
    lock_cred_set_table(NULL);
    CHECK(lock_cred_pin_match(demo_pin, LOCK_PIN_LEN) == 1);
    CHECK(lock_cred_card_match(card_a, 4u) == 1);
    CHECK(lock_cred_card_match(card_x, 4u) == 0);
}

int main(void)
{
    test_pin();
    test_pin_variable_len();
    test_card();
    test_dynamic();

    printf("test_lock_cred: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
