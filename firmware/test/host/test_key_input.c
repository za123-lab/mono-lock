/*
 * test_key_input.c — 按键输入状态机主机单测（纯 C，无 HAL/RTOS）。
 * 覆盖：前导零、最长 16 位、第 17 位溢出锁存与提交整次拒绝、短按退格、
 *       长按取消且不再触发退格（并清除溢出）、模式切换清缓冲与溢出、D 重播、
 *       15 s 空闲超时（并清除溢出）、# 提交、多键锁出、换键滚动、
 *       一次提交槽、uint32 毫秒回绕、NULL 防御。
 */
#include <stdio.h>
#include <stdint.h>
#include "key_input.h"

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

static key_input_result_t tick(key_input_t *ki, uint8_t key, uint32_t t)
{
    key_input_result_t r;

    r.event = KI_EV_NONE;
    r.mode = 0U;
    r.len = 0U;
    (void)key_input_tick(ki, key, t, &r);
    return r;
}

/* 按下并松开一个键（间隔 20 ms），返回有效事件（按下或松开时产生的事件）。 */
static key_input_result_t tap(key_input_t *ki, uint8_t key, uint32_t *t)
{
    key_input_result_t r1 = tick(ki, key, *t);
    key_input_result_t r2;

    *t += 20U;
    r2 = tick(ki, (uint8_t)KEYPAD_KEY_NONE, *t);
    *t += 20U;
    return (r2.event != KI_EV_NONE) ? r2 : r1;
}

static uint8_t digit_key(uint8_t d)
{
    return (uint8_t)KEYPAD_KEY_0 + d;
}

static void type_digits(key_input_t *ki, const uint8_t *ds, uint8_t n, uint32_t *t)
{
    uint8_t i;
    key_input_result_t r;

    for (i = 0U; i < n; i++)
    {
        r = tap(ki, digit_key(ds[i]), t);
        CHECK(r.event == KI_EV_APPEND);
    }
}

static void test_init_and_null(void)
{
    key_input_t ki;
    key_input_result_t r;
    uint8_t buf[4];

    key_input_init(&ki, 100U);
    CHECK(key_input_mode(&ki) == (uint8_t)KI_MODE_PIN);
    CHECK(key_input_len(&ki) == 0U);

    key_input_init(NULL, 0U);
    CHECK(key_input_len(NULL) == 0U);
    CHECK(key_input_mode(NULL) == (uint8_t)KI_MODE_PIN);
    CHECK(key_input_take_submit(NULL, buf, 4U) == 0);
    r.event = KI_EV_CANCEL;
    CHECK(key_input_tick(NULL, (uint8_t)KEYPAD_KEY_1, 0U, &r) == KI_EV_NONE);
    CHECK(r.event == KI_EV_NONE);
    CHECK(r.mode == (uint8_t)KI_MODE_PIN);
    CHECK(r.len == 0U);
    CHECK(key_input_tick(NULL, (uint8_t)KEYPAD_KEY_1, 0U, NULL) == KI_EV_NONE);
}

static void test_prefix_zero_and_submit(void)
{
    key_input_t ki;
    uint32_t t = 1000U;
    uint8_t seq[6] = { 0U, 0U, 1U, 2U, 3U, 0U };
    uint8_t out[8];
    key_input_result_t r;
    int n;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 6U, &t);
    CHECK(key_input_len(&ki) == 6U);

    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(r.len == 6U);
    CHECK(r.mode == (uint8_t)KI_MODE_PIN);
    CHECK(key_input_len(&ki) == 0U); /* 完成后清空编辑缓冲 */

    n = key_input_take_submit(&ki, out, sizeof(out));
    CHECK(n == 6);
    CHECK(out[0] == 0U && out[1] == 0U && out[2] == 1U);
    CHECK(out[3] == 2U && out[4] == 3U && out[5] == 0U);

    /* 一次提交槽：取走后清空。 */
    CHECK(key_input_take_submit(&ki, out, sizeof(out)) == 0);

    /* 空缓冲按 # 忽略。 */
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_take_submit(&ki, out, sizeof(out)) == 0);
}

static void test_max_len_and_full(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint32_t s;
    uint8_t i;
    uint8_t out[KEY_INPUT_BUF_MAX];
    key_input_result_t r;
    int n;

    key_input_init(&ki, t);
    for (i = 0U; i < KEY_INPUT_BUF_MAX; i++)
    {
        r = tap(&ki, digit_key((uint8_t)(i % 10U)), &t);
        CHECK(r.event == KI_EV_APPEND);
        CHECK(r.len == (uint8_t)(i + 1U));
    }
    CHECK(key_input_len(&ki) == KEY_INPUT_BUF_MAX);

    /* 第 17 位：忽略并报 FULL，长度不变，同时锁存溢出。 */
    r = tap(&ki, digit_key(9U), &t);
    CHECK(r.event == KI_EV_FULL);
    CHECK(r.len == KEY_INPUT_BUF_MAX);

    /* 溢出后提交：整次拒绝（SUBMIT len=0），不向提交槽写入截断前缀。 */
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(r.len == 0U);
    CHECK(key_input_len(&ki) == 0U);
    n = key_input_take_submit(&ki, out, (uint8_t)sizeof(out));
    CHECK(n == 0);

    /* 溢出后的截断前缀不得重新有效：短按退格不解除溢出，提交仍整次拒绝。 */
    for (i = 0U; i < KEY_INPUT_BUF_MAX; i++)
    {
        r = tap(&ki, digit_key((uint8_t)(i % 10U)), &t);
        CHECK(r.event == KI_EV_APPEND);
    }
    r = tap(&ki, digit_key(9U), &t);
    CHECK(r.event == KI_EV_FULL);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_STAR, &t);
    CHECK(r.event == KI_EV_BACKSPACE);
    CHECK(r.len == (uint8_t)(KEY_INPUT_BUF_MAX - 1U));
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(r.len == 0U);
    CHECK(key_input_len(&ki) == 0U);
    CHECK(key_input_take_submit(&ki, out, (uint8_t)sizeof(out)) == 0);

    /* 长按取消清除溢出状态；之后正常输入可提交。 */
    for (i = 0U; i < KEY_INPUT_BUF_MAX; i++)
    {
        r = tap(&ki, digit_key(1U), &t);
        CHECK(r.event == KI_EV_APPEND);
    }
    r = tap(&ki, digit_key(2U), &t);
    CHECK(r.event == KI_EV_FULL);
    s = t;
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s);
    CHECK(r.event == KI_EV_NONE);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s + 800U);
    CHECK(r.event == KI_EV_CANCEL);
    CHECK(r.len == 0U);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, s + 820U);
    CHECK(r.event == KI_EV_NONE);
    t = s + 840U;
    r = tap(&ki, digit_key(5U), &t);
    CHECK(r.event == KI_EV_APPEND);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(r.len == 1U);
    CHECK(key_input_take_submit(&ki, out, (uint8_t)sizeof(out)) == 1);
    CHECK(out[0] == 5U);

    /* 切模式（A/B/C）清除溢出状态；之后正常输入可提交。 */
    for (i = 0U; i < KEY_INPUT_BUF_MAX; i++)
    {
        r = tap(&ki, digit_key(3U), &t);
        CHECK(r.event == KI_EV_APPEND);
    }
    r = tap(&ki, digit_key(4U), &t);
    CHECK(r.event == KI_EV_FULL);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_A, &t);
    CHECK(r.event == KI_EV_MODE);
    CHECK(key_input_len(&ki) == 0U);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t); /* 空提交仍忽略 */
    CHECK(r.event == KI_EV_NONE);
    r = tap(&ki, digit_key(6U), &t);
    CHECK(r.event == KI_EV_APPEND);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(r.len == 1U);
    CHECK(key_input_take_submit(&ki, out, (uint8_t)sizeof(out)) == 1);
    CHECK(out[0] == 6U);

    /* 空闲 15 s 超时清除溢出状态；之后正常输入可提交。 */
    for (i = 0U; i < KEY_INPUT_BUF_MAX; i++)
    {
        r = tap(&ki, digit_key(7U), &t);
        CHECK(r.event == KI_EV_APPEND);
    }
    r = tap(&ki, digit_key(8U), &t);
    CHECK(r.event == KI_EV_FULL);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, t + 14980U);
    CHECK(r.event == KI_EV_TIMEOUT);
    t += 15000U;
    r = tap(&ki, digit_key(9U), &t);
    CHECK(r.event == KI_EV_APPEND);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(r.len == 1U);
    CHECK(key_input_take_submit(&ki, out, (uint8_t)sizeof(out)) == 1);
    CHECK(out[0] == 9U);
}

static void test_backspace_short_star(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t seq[3] = { 7U, 8U, 9U };
    uint8_t out[4];
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 3U, &t);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_STAR, &t); /* 20 ms 松开：短按 */
    CHECK(r.event == KI_EV_BACKSPACE);
    CHECK(r.len == 2U);
    CHECK(key_input_len(&ki) == 2U);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_STAR, &t);
    CHECK(r.event == KI_EV_BACKSPACE);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_STAR, &t);
    CHECK(r.event == KI_EV_BACKSPACE);
    CHECK(key_input_len(&ki) == 0U);
    /* 空缓冲退格无事件。 */
    r = tap(&ki, (uint8_t)KEYPAD_KEY_STAR, &t);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_take_submit(&ki, out, sizeof(out)) == 0);
}

static void test_long_star_cancel_no_short(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t seq[3] = { 1U, 2U, 3U };
    uint32_t s;
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 3U, &t);
    s = t;
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 3U);

    /* 达到阈值前（799 ms）不取消。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s + 799U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 3U);

    /* 恰在 800 ms 触发取消：清空、回 PIN 待机、只报一次。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s + 800U);
    CHECK(r.event == KI_EV_CANCEL);
    CHECK(r.len == 0U);
    CHECK(r.mode == (uint8_t)KI_MODE_PIN);
    CHECK(key_input_len(&ki) == 0U);

    /* 持续按住不再重复事件。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s + 810U);
    CHECK(r.event == KI_EV_NONE);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s + 900U);
    CHECK(r.event == KI_EV_NONE);

    /* 长按后松开不得再当短按退格（且缓冲保持为空）。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, s + 950U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 0U);

    /* 之后正常输入恢复。 */
    t = s + 1000U;
    r = tap(&ki, digit_key(5U), &t);
    CHECK(r.event == KI_EV_APPEND);
    CHECK(key_input_len(&ki) == 1U);
}

static void test_star_release_before_threshold(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t seq[2] = { 4U, 6U };
    uint32_t s;
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 2U, &t);
    s = t;
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s);
    CHECK(r.event == KI_EV_NONE);
    /* 在 799 ms 松开：仍是短按退格。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, s + 799U);
    CHECK(r.event == KI_EV_BACKSPACE);
    CHECK(r.len == 1U);
    CHECK(key_input_len(&ki) == 1U);
}

static void test_mode_keys_and_digit_entry(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t seq[2] = { 8U, 9U };
    uint8_t out[4];
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 2U, &t);

    /* D 重播：不改模式、不清缓冲。 */
    r = tap(&ki, (uint8_t)KEYPAD_KEY_D, &t);
    CHECK(r.event == KI_EV_REPLAY);
    CHECK(r.mode == (uint8_t)KI_MODE_PIN);
    CHECK(r.len == 2U);
    CHECK(key_input_len(&ki) == 2U);

    /* B 切指纹并清缓冲。 */
    r = tap(&ki, (uint8_t)KEYPAD_KEY_B, &t);
    CHECK(r.event == KI_EV_MODE);
    CHECK(r.mode == (uint8_t)KI_MODE_FINGER);
    CHECK(r.len == 0U);
    CHECK(key_input_len(&ki) == 0U);

    /* 指纹模式下直接输数字进入 PIN 并追加。 */
    r = tap(&ki, digit_key(0U), &t);
    CHECK(r.event == KI_EV_APPEND);
    CHECK(r.mode == (uint8_t)KI_MODE_PIN);
    CHECK(r.len == 1U);

    /* C 切刷卡并清缓冲；D 保留 CARD 模式。 */
    r = tap(&ki, (uint8_t)KEYPAD_KEY_C, &t);
    CHECK(r.event == KI_EV_MODE);
    CHECK(r.mode == (uint8_t)KI_MODE_CARD);
    CHECK(r.len == 0U);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_D, &t);
    CHECK(r.event == KI_EV_REPLAY);
    CHECK(r.mode == (uint8_t)KI_MODE_CARD);

    /* A 回 PIN；随后输入可提交，前导零保留。 */
    r = tap(&ki, (uint8_t)KEYPAD_KEY_A, &t);
    CHECK(r.event == KI_EV_MODE);
    CHECK(r.mode == (uint8_t)KI_MODE_PIN);
    r = tap(&ki, digit_key(0U), &t);
    CHECK(r.event == KI_EV_APPEND);
    r = tap(&ki, digit_key(0U), &t);
    CHECK(r.event == KI_EV_APPEND);
    r = tap(&ki, digit_key(7U), &t);
    CHECK(r.event == KI_EV_APPEND);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(r.len == 3U);
    CHECK(key_input_take_submit(&ki, out, sizeof(out)) == 3);
    CHECK(out[0] == 0U && out[1] == 0U && out[2] == 7U);
}

static void test_idle_timeout(void)
{
    key_input_t ki;
    uint32_t t = 1000U;
    uint8_t seq[2] = { 1U, 2U };
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 2U, &t);
    /* t 为最后一次松开后下一 tick 时刻；最后一次活动在 t-20。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, t + 14979U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 2U);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, t + 14980U);
    CHECK(r.event == KI_EV_TIMEOUT);
    CHECK(r.len == 0U);
    CHECK(key_input_len(&ki) == 0U);
    /* 已清空后不再重复报 TIMEOUT。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, t + 20000U);
    CHECK(r.event == KI_EV_NONE);

    /* 空缓冲不产生超时事件。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, t + 50000U);
    CHECK(r.event == KI_EV_NONE);
}

static void test_idle_timeout_reset_by_activity(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t seq[2] = { 3U, 4U };
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 2U, &t);
    /* 14 s 后再按一个键：活动刷新，计时重来。 */
    t += 14000U;
    r = tap(&ki, digit_key(5U), &t);
    CHECK(r.event == KI_EV_APPEND);
    CHECK(key_input_len(&ki) == 3U);
    /* 距新活动 14.9 s 仍保留。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, t + 14900U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 3U);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, t + 14980U);
    CHECK(r.event == KI_EV_TIMEOUT);
}

static void test_multikey_lockout(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t seq[2] = { 1U, 2U };
    uint8_t out[4];
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 2U, &t);

    /* 多键：拒收一次，已有缓冲保留。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_MULTI, t);
    CHECK(r.event == KI_EV_REJECT_MULTI);
    CHECK(r.len == 2U);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_MULTI, t + 10U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 2U);

    /* 未全松前即使收到数字也忽略。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_3, t + 20U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 2U);

    /* 全松后恢复。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, t + 30U);
    CHECK(r.event == KI_EV_NONE);
    t += 40U;
    r = tap(&ki, digit_key(3U), &t);
    CHECK(r.event == KI_EV_APPEND);
    CHECK(r.len == 3U);

    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(key_input_take_submit(&ki, out, sizeof(out)) == 3);
    CHECK(out[0] == 1U && out[1] == 2U && out[2] == 3U);
}

static void test_multikey_cancels_pending_star(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t seq[2] = { 6U, 7U };
    uint32_t s;
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 2U, &t);
    s = t;
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s);
    CHECK(r.event == KI_EV_NONE);

    /* 按住 * 期间出现多键：终止 * 跟踪，后续全松不再退格。 */
    r = tick(&ki, (uint8_t)KEYPAD_KEY_MULTI, s + 50U);
    CHECK(r.event == KI_EV_REJECT_MULTI);
    CHECK(key_input_len(&ki) == 2U);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, s + 60U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 2U);
    r = tick(&ki, (uint8_t)KEYPAD_KEY_NONE, s + 1000U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 2U);
}

static void test_rollover_star_to_digit(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t out[4];
    uint32_t s;
    key_input_result_t r;

    key_input_init(&ki, t);
    r = tap(&ki, digit_key(1U), &t);
    CHECK(r.event == KI_EV_APPEND);
    CHECK(key_input_len(&ki) == 1U);

    /* 按住 * 100 ms 后直接换键为 3（未出现全松帧）：先按 * 短按退格，再追加 3。 */
    s = t;
    r = tick(&ki, (uint8_t)KEYPAD_KEY_STAR, s);
    CHECK(r.event == KI_EV_NONE);
    r = tick(&ki, digit_key(3U), s + 100U);
    CHECK(r.event == KI_EV_APPEND);
    CHECK(r.len == 1U);
    t = s + 120U;
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(key_input_take_submit(&ki, out, sizeof(out)) == 1);
    CHECK(out[0] == 3U);
}

static void test_held_digit_no_repeat(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    key_input_result_t r;

    key_input_init(&ki, t);
    r = tick(&ki, digit_key(4U), t);
    CHECK(r.event == KI_EV_APPEND);
    r = tick(&ki, digit_key(4U), t + 10U);
    CHECK(r.event == KI_EV_NONE);
    r = tick(&ki, digit_key(4U), t + 500U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki) == 1U);
}

static void test_take_submit_limits(void)
{
    key_input_t ki;
    uint32_t t = 0U;
    uint8_t seq[6] = { 0U, 1U, 2U, 3U, 4U, 5U };
    uint8_t small[3];
    uint8_t out[8];
    key_input_result_t r;

    key_input_init(&ki, t);
    type_digits(&ki, seq, 6U, &t);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);

    /* 容量不足：返回 -1 且槽清零，不留下可反复读取的 PIN。 */
    CHECK(key_input_take_submit(&ki, small, (uint8_t)sizeof(small)) == -1);
    CHECK(key_input_take_submit(&ki, out, (uint8_t)sizeof(out)) == 0);

    /* NULL 输出：返回 -1 且槽清零。 */
    r = tap(&ki, digit_key(9U), &t);
    CHECK(r.event == KI_EV_APPEND);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(key_input_take_submit(&ki, NULL, 8U) == -1);
    CHECK(key_input_take_submit(&ki, out, 8U) == 0);
}

static void test_uint32_wrap(void)
{
    key_input_t ki;
    key_input_t ki2;
    uint32_t t = 0xFFFFFFF0U;
    uint32_t s = 0xFFFFFFE0U;
    uint8_t out[4];
    key_input_result_t r;

    /* A) 输入/提交跨越 0xFFFFFFFF -> 0。 */
    key_input_init(&ki, t);
    r = tap(&ki, digit_key(7U), &t); /* 按下 0xFFFFFFF0，松开跨过 0xFFFFFFFF -> 0 */
    CHECK(r.event == KI_EV_APPEND);
    CHECK(key_input_len(&ki) == 1U);
    CHECK(t < 0x100U);
    r = tap(&ki, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(key_input_take_submit(&ki, out, sizeof(out)) == 1);
    CHECK(out[0] == 7U);

    /* B) 长按取消阈值跨回绕：0xFFFFFFE0 -> 0x00000300 恰为 800 ms。 */
    t = 0xFFFFFF00U;
    key_input_init(&ki2, t);
    r = tap(&ki2, digit_key(6U), &t);
    CHECK(r.event == KI_EV_APPEND);
    CHECK(key_input_len(&ki2) == 1U);
    CHECK(t == 0xFFFFFF28U);
    /* 从活动时刻起算在 15 s 内按下 *，再跨回绕保持。 */
    s = 0xFFFFFFE0U;
    r = tick(&ki2, (uint8_t)KEYPAD_KEY_STAR, s);
    CHECK(r.event == KI_EV_NONE);
    r = tick(&ki2, (uint8_t)KEYPAD_KEY_STAR, s + 799U);
    CHECK(r.event == KI_EV_NONE);
    CHECK(key_input_len(&ki2) == 1U);
    r = tick(&ki2, (uint8_t)KEYPAD_KEY_STAR, s + 800U);
    CHECK(r.event == KI_EV_CANCEL);
    CHECK(key_input_len(&ki2) == 0U);

    /* 回绕后重新输入并提交。 */
    t = 0x00000320U;
    r = tap(&ki2, digit_key(8U), &t);
    CHECK(r.event == KI_EV_APPEND);
    r = tap(&ki2, (uint8_t)KEYPAD_KEY_HASH, &t);
    CHECK(r.event == KI_EV_SUBMIT);
    CHECK(key_input_take_submit(&ki2, out, sizeof(out)) == 1);
    CHECK(out[0] == 8U);
}

int main(void)
{
    test_init_and_null();
    test_prefix_zero_and_submit();
    test_max_len_and_full();
    test_backspace_short_star();
    test_long_star_cancel_no_short();
    test_star_release_before_threshold();
    test_mode_keys_and_digit_entry();
    test_idle_timeout();
    test_idle_timeout_reset_by_activity();
    test_multikey_lockout();
    test_multikey_cancels_pending_star();
    test_rollover_star_to_digit();
    test_held_digit_no_repeat();
    test_take_submit_limits();
    test_uint32_wrap();

    printf("test_key_input: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
