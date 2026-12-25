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

int main(void)
{
    test_pin();
    test_card();

    printf("test_lock_cred: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
