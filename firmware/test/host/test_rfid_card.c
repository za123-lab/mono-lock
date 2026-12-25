/*
 * test_rfid_card.c — RFID 在场状态机主机单元测试（gcc）。
 * 覆盖：去抖（未满帧不报）、稳定出现报一次、保持不重复、移开去抖后报 removed、
 *       换卡报新 present、抖动不误报、UID 长度 4/7/10、非法 UID 视为无卡、uint32 回绕、
 *       age 与状态查询、间隔超窗口重置候选。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "rfid_card.h"

static int g_checks;
static int g_failures;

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

static const uint8_t UID_A[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
static const uint8_t UID_B[7] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07 };
static const uint8_t UID_C[10] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA };

static void test_debounce_present(void)
{
    rfid_card_t s;
    uint8_t out[RFID_CARD_UID_MAX];

    rfid_card_init(&s, 2u, 0u);
    CHECK(rfid_card_state(&s) == RFID_CARD_IDLE);

    /* 第 1 帧出现：未满 2 帧，不报。 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 10u) == RFID_EV_NONE);
    CHECK(rfid_card_state(&s) == RFID_CARD_IDLE);
    /* 第 2 帧同卡：稳定，报 PRESENT。 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 20u) == RFID_EV_PRESENT);
    CHECK(rfid_card_state(&s) == RFID_CARD_PRESENT);
    CHECK(rfid_card_uid(&s, out) == 4u);
    CHECK(memcmp(out, UID_A, 4u) == 0);
    /* 持续同卡：不再报。 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 30u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 40u) == RFID_EV_NONE);
}

static void test_removed(void)
{
    rfid_card_t s;

    rfid_card_init(&s, 2u, 0u);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 10u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 20u) == RFID_EV_PRESENT);
    /* 移开第 1 帧：不报。 */
    CHECK(rfid_card_feed(&s, 0u, NULL, 0u, 30u) == RFID_EV_NONE);
    CHECK(rfid_card_state(&s) == RFID_CARD_PRESENT);
    /* 移开第 2 帧：报 REMOVED。 */
    CHECK(rfid_card_feed(&s, 0u, NULL, 0u, 40u) == RFID_EV_REMOVED);
    CHECK(rfid_card_state(&s) == RFID_CARD_IDLE);
    /* 持续无卡：不再报。 */
    CHECK(rfid_card_feed(&s, 0u, NULL, 0u, 50u) == RFID_EV_NONE);
    /* 再贴同卡：重新报 PRESENT（移开再贴可重报）。 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 60u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 70u) == RFID_EV_PRESENT);
}

static void test_change_card(void)
{
    rfid_card_t s;
    uint8_t out[RFID_CARD_UID_MAX];

    rfid_card_init(&s, 2u, 0u);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 10u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 20u) == RFID_EV_PRESENT);
    /* 未移开直接换卡 B（7 字节）：需连续 2 帧，报新 PRESENT。 */
    CHECK(rfid_card_feed(&s, 1u, UID_B, 7u, 30u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_B, 7u, 40u) == RFID_EV_PRESENT);
    CHECK(rfid_card_uid(&s, out) == 7u);
    CHECK(memcmp(out, UID_B, 7u) == 0);
    /* 再换 10 字节卡 C。 */
    CHECK(rfid_card_feed(&s, 1u, UID_C, 10u, 50u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_C, 10u, 60u) == RFID_EV_PRESENT);
    CHECK(rfid_card_uid(&s, out) == 10u);
    CHECK(memcmp(out, UID_C, 10u) == 0);
}

static void test_jitter(void)
{
    rfid_card_t s;

    rfid_card_init(&s, 3u, 0u);
    /* 抖动：出现/消失交替，每段只 1 帧，均不足 3 帧，不应报任何事件。 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 10u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 0u, NULL, 0u, 20u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 30u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 0u, NULL, 0u, 40u) == RFID_EV_NONE);
    CHECK(rfid_card_state(&s) == RFID_CARD_IDLE);
    /* 连续 3 帧出现才确认。 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 50u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 60u) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 70u) == RFID_EV_PRESENT);
}

static void test_invalid_uid(void)
{
    rfid_card_t s;

    rfid_card_init(&s, 1u, 0u);
    /* present=1 但 uid_len=0：按无卡处理，不报。 */
    CHECK(rfid_card_feed(&s, 1u, NULL, 0u, 10u) == RFID_EV_NONE);
    CHECK(rfid_card_state(&s) == RFID_CARD_IDLE);
    /* 有效 4 字节卡，debounce=1 一帧即报。 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 20u) == RFID_EV_PRESENT);
    /* 之后给超长 uid_len=11：按无卡，因 debounce=1 立即报 REMOVED。 */
    CHECK(rfid_card_feed(&s, 1u, UID_C, 11u, 30u) == RFID_EV_REMOVED);
}

static void test_age_and_wrap(void)
{
    rfid_card_t s;
    uint32_t base = 0xFFFFFFF0u;

    rfid_card_init(&s, 2u, base);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, base) == RFID_EV_NONE);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, base + 10u) == RFID_EV_PRESENT);
    /* 第二次采样确认在场，从 0xFFFFFFFA 起算，之后跨回绕。 */
    CHECK(rfid_card_state_age_ms(&s, base + 10u) == 0u);
    CHECK(rfid_card_state_age_ms(&s, base + 20u) == 10u);
    CHECK(rfid_card_state_age_ms(&s, base + 30u) == 20u);
}

static void test_gap_reset(void)
{
    rfid_card_t s;

    rfid_card_init(&s, 3u, 0u);
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 10u) == RFID_EV_NONE); /* 候选 cnt=1 */
    /* 长停顿 5000ms(> GAP_RESET 2000ms)：下一帧同卡应重置候选而非直接凑满。 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 5010u) == RFID_EV_NONE); /* 重置后 cnt=1 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 5020u) == RFID_EV_NONE); /* cnt=2 */
    CHECK(rfid_card_feed(&s, 1u, UID_A, 4u, 5030u) == RFID_EV_PRESENT); /* cnt=3 稳定 */
}

int main(void)
{
    test_debounce_present();
    test_removed();
    test_change_card();
    test_jitter();
    test_invalid_uid();
    test_age_and_wrap();
    test_gap_reset();

    printf("test_rfid_card: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
