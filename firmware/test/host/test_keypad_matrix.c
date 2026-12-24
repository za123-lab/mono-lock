/*
 * test_keypad_matrix.c — 4x4 矩阵键盘物理层主机单测（纯 C，无 HAL/RTOS）。
 * 覆盖：键位映射/越界、整帧消抖、毛刺、单键按下/松开、换键滚动、
 *       多键拒收、2x2 鬼键、锁出至全释放、NULL 防御。
 */
#include <stdio.h>
#include <stdint.h>
#include "keypad_matrix.h"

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

static uint16_t pos(uint8_t r, uint8_t c)
{
    return (uint16_t)(1U << (r * 4U + c));
}

/* 连续喂入同一掩码 n 帧，返回最后一帧事件。 */
static keypad_events_t feed_n(keypad_matrix_t *m, uint16_t raw, int n)
{
    keypad_events_t ev;
    int i;

    ev.count = 0U;
    for (i = 0; i < n; i++)
    {
        keypad_matrix_feed(m, raw, &ev);
    }
    return ev;
}

static void test_lookup(void)
{
    CHECK(keypad_matrix_lookup(0U, 0U) == KEYPAD_KEY_1);
    CHECK(keypad_matrix_lookup(0U, 1U) == KEYPAD_KEY_2);
    CHECK(keypad_matrix_lookup(0U, 2U) == KEYPAD_KEY_3);
    CHECK(keypad_matrix_lookup(0U, 3U) == KEYPAD_KEY_A);
    CHECK(keypad_matrix_lookup(1U, 0U) == KEYPAD_KEY_4);
    CHECK(keypad_matrix_lookup(1U, 1U) == KEYPAD_KEY_5);
    CHECK(keypad_matrix_lookup(1U, 2U) == KEYPAD_KEY_6);
    CHECK(keypad_matrix_lookup(1U, 3U) == KEYPAD_KEY_B);
    CHECK(keypad_matrix_lookup(2U, 0U) == KEYPAD_KEY_7);
    CHECK(keypad_matrix_lookup(2U, 1U) == KEYPAD_KEY_8);
    CHECK(keypad_matrix_lookup(2U, 2U) == KEYPAD_KEY_9);
    CHECK(keypad_matrix_lookup(2U, 3U) == KEYPAD_KEY_C);
    CHECK(keypad_matrix_lookup(3U, 0U) == KEYPAD_KEY_STAR);
    CHECK(keypad_matrix_lookup(3U, 1U) == KEYPAD_KEY_0);
    CHECK(keypad_matrix_lookup(3U, 2U) == KEYPAD_KEY_HASH);
    CHECK(keypad_matrix_lookup(3U, 3U) == KEYPAD_KEY_D);
    CHECK(keypad_matrix_lookup(4U, 0U) == KEYPAD_KEY_NONE);
    CHECK(keypad_matrix_lookup(0U, 4U) == KEYPAD_KEY_NONE);
}

static void test_debounce_and_single_key(void)
{
    keypad_matrix_t m;
    keypad_events_t ev;

    keypad_matrix_init(&m);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_NONE);

    /* 2 帧不够，第 3 帧才 PRESS。 */
    ev = feed_n(&m, pos(0U, 0U), 1);
    CHECK(ev.count == 0U);
    ev = feed_n(&m, pos(0U, 0U), 1);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_NONE);
    ev = feed_n(&m, pos(0U, 0U), 1);
    CHECK(ev.count == 1U);
    CHECK(ev.ev[0].type == KEYPAD_EV_PRESS);
    CHECK(ev.ev[0].key == (uint8_t)KEYPAD_KEY_1);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_1);

    /* 持续按住不再重复 PRESS。 */
    ev = feed_n(&m, pos(0U, 0U), 5);
    CHECK(ev.count == 0U);

    /* 释放：2 帧不够，第 3 帧 RELEASE。 */
    ev = feed_n(&m, 0U, 2);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_1);
    ev = feed_n(&m, 0U, 1);
    CHECK(ev.count == 1U);
    CHECK(ev.ev[0].type == KEYPAD_EV_RELEASE);
    CHECK(ev.ev[0].key == (uint8_t)KEYPAD_KEY_1);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_NONE);
}

static void test_glitch_ignored(void)
{
    keypad_matrix_t m;
    keypad_events_t ev;

    keypad_matrix_init(&m);
    /* 单帧/两帧毛刺不得产生事件。 */
    ev = feed_n(&m, pos(1U, 2U), 2);
    CHECK(ev.count == 0U);
    ev = feed_n(&m, 0U, 3);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_NONE);
}

static void test_all_sixteen_keys(void)
{
    keypad_matrix_t m;
    keypad_events_t ev;
    uint8_t r;
    uint8_t c;

    keypad_matrix_init(&m);
    for (r = 0U; r < 4U; r++)
    {
        for (c = 0U; c < 4U; c++)
        {
            uint8_t expect = keypad_matrix_lookup(r, c);

            ev = feed_n(&m, pos(r, c), 3);
            CHECK(ev.count == 1U);
            CHECK(ev.ev[0].type == KEYPAD_EV_PRESS);
            CHECK(ev.ev[0].key == expect);
            CHECK(keypad_matrix_held(&m) == expect);

            ev = feed_n(&m, 0U, 3);
            CHECK(ev.count == 1U);
            CHECK(ev.ev[0].type == KEYPAD_EV_RELEASE);
            CHECK(ev.ev[0].key == expect);
            CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_NONE);
        }
    }
}

static void test_rollover_key_change(void)
{
    keypad_matrix_t m;
    keypad_events_t ev;

    keypad_matrix_init(&m);
    ev = feed_n(&m, pos(0U, 0U), 3);
    CHECK(ev.count == 1U);
    CHECK(ev.ev[0].key == (uint8_t)KEYPAD_KEY_1);

    /* 未全松直接变为另一单键：RELEASE(旧) + PRESS(新)。 */
    ev = feed_n(&m, pos(0U, 1U), 3);
    CHECK(ev.count == 2U);
    CHECK(ev.ev[0].type == KEYPAD_EV_RELEASE);
    CHECK(ev.ev[0].key == (uint8_t)KEYPAD_KEY_1);
    CHECK(ev.ev[1].type == KEYPAD_EV_PRESS);
    CHECK(ev.ev[1].key == (uint8_t)KEYPAD_KEY_2);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_2);
}

static void test_multikey_reject_and_lockout(void)
{
    keypad_matrix_t m;
    keypad_events_t ev;

    keypad_matrix_init(&m);
    /* 单键已稳定，再加一键 -> RELEASE + REJECT。 */
    ev = feed_n(&m, pos(0U, 0U), 3);
    CHECK(ev.ev[0].key == (uint8_t)KEYPAD_KEY_1);
    ev = feed_n(&m, (uint16_t)(pos(0U, 0U) | pos(1U, 1U)), 3);
    CHECK(ev.count == 2U);
    CHECK(ev.ev[0].type == KEYPAD_EV_RELEASE);
    CHECK(ev.ev[1].type == KEYPAD_EV_REJECT);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_MULTI);

    /* 两键持续按住：不再重复 REJECT。 */
    ev = feed_n(&m, (uint16_t)(pos(0U, 0U) | pos(1U, 1U)), 4);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_MULTI);

    /* 只松一键剩单键：锁出中，不产生 PRESS。 */
    ev = feed_n(&m, pos(0U, 0U), 4);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_MULTI);

    /* 全释放：解除锁出（旧键早已释放，无 RELEASE 事件）。 */
    ev = feed_n(&m, 0U, 3);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_NONE);

    /* 恢复后单键正常。 */
    ev = feed_n(&m, pos(0U, 1U), 3);
    CHECK(ev.count == 1U);
    CHECK(ev.ev[0].type == KEYPAD_EV_PRESS);
    CHECK(ev.ev[0].key == (uint8_t)KEYPAD_KEY_2);
}

static void test_simultaneous_multikey_from_idle(void)
{
    keypad_matrix_t m;
    keypad_events_t ev;

    keypad_matrix_init(&m);
    ev = feed_n(&m, (uint16_t)(pos(2U, 1U) | pos(3U, 2U)), 3);
    CHECK(ev.count == 1U);
    CHECK(ev.ev[0].type == KEYPAD_EV_REJECT);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_MULTI);

    ev = feed_n(&m, 0U, 3);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_NONE);
}

static void test_ghost_detection(void)
{
    uint16_t two_same_row = (uint16_t)(pos(0U, 0U) | pos(0U, 1U));
    uint16_t l_shape = (uint16_t)(pos(0U, 0U) | pos(0U, 1U) | pos(1U, 0U));
    uint16_t rect = (uint16_t)(pos(0U, 0U) | pos(0U, 1U) | pos(1U, 0U) | pos(1U, 1U));
    uint16_t diag = (uint16_t)(pos(0U, 0U) | pos(1U, 1U));
    keypad_matrix_t m;
    keypad_events_t ev;

    CHECK(keypad_matrix_is_ghost(0U) == 0);
    CHECK(keypad_matrix_is_ghost(pos(0U, 0U)) == 0);
    CHECK(keypad_matrix_is_ghost(two_same_row) == 0);
    CHECK(keypad_matrix_is_ghost(l_shape) == 0);
    CHECK(keypad_matrix_is_ghost(diag) == 0);
    CHECK(keypad_matrix_is_ghost(rect) == 1);
    CHECK(keypad_matrix_is_ghost((uint16_t)(pos(2U, 1U) | pos(2U, 3U) | pos(3U, 1U) | pos(3U, 3U))) == 1);

    /* 鬼键与多键同样拒收并锁出。 */
    keypad_matrix_init(&m);
    ev = feed_n(&m, rect, 3);
    CHECK(ev.count == 1U);
    CHECK(ev.ev[0].type == KEYPAD_EV_REJECT);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_MULTI);
    ev = feed_n(&m, pos(0U, 0U), 4);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_MULTI);
    ev = feed_n(&m, 0U, 3);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_NONE);
}

static void test_null_safety(void)
{
    keypad_matrix_t m;
    keypad_events_t ev;

    keypad_matrix_init(NULL);
    keypad_matrix_feed(NULL, pos(0U, 0U), &ev);
    CHECK(ev.count == 0U);
    CHECK(keypad_matrix_held(NULL) == KEYPAD_KEY_NONE);

    keypad_matrix_init(&m);
    keypad_matrix_feed(&m, pos(0U, 0U), NULL);
    keypad_matrix_feed(&m, pos(0U, 0U), NULL);
    keypad_matrix_feed(&m, pos(0U, 0U), NULL);
    CHECK(keypad_matrix_held(&m) == KEYPAD_KEY_1);
}

int main(void)
{
    test_lookup();
    test_debounce_and_single_key();
    test_glitch_ignored();
    test_all_sixteen_keys();
    test_rollover_key_change();
    test_multikey_reject_and_lockout();
    test_simultaneous_multikey_from_idle();
    test_ghost_detection();
    test_null_safety();

    printf("test_keypad_matrix: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
