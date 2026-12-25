/*
 * test_rgb_indicator.c — M2 RGB 状态灯逻辑主机单测（gcc，无 HAL/RTOS）。
 * 覆盖：状态→颜色映射、ERROR=OFF、常亮、闪烁相位（前亮后灭）、周期 0、NULL 防御。
 */
#include <stdio.h>
#include <stdint.h>
#include "rgb_indicator.h"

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

static void test_state_color(void)
{
    CHECK(rgb_state_color(RGB_ST_IDLE) == RGB_COLOR_RED);
    CHECK(rgb_state_color(RGB_ST_AUTH) == RGB_COLOR_RED);
    CHECK(rgb_state_color(RGB_ST_UNLOCKED) == RGB_COLOR_GREEN);
    CHECK(rgb_state_color(RGB_ST_DENIED) == RGB_COLOR_RED);
    CHECK(rgb_state_color(RGB_ST_ADMIN) == RGB_COLOR_CYAN);
    CHECK(rgb_state_color(RGB_ST_ERROR) == RGB_COLOR_OFF);
    CHECK(rgb_state_color((rgb_state_t)99) == RGB_COLOR_OFF);
}

static void test_steady(void)
{
    rgb_indicator_t ind;

    rgb_indicator_init(&ind, RGB_ST_UNLOCKED, 0U, 0U, 1000U);
    CHECK(rgb_indicator_tick(&ind, 1000U) == RGB_COLOR_GREEN);
    CHECK(rgb_indicator_tick(&ind, 5000U) == RGB_COLOR_GREEN);
    CHECK(rgb_indicator_tick(&ind, 999999U) == RGB_COLOR_GREEN);

    /* ERROR 无论是否 blink 恒 OFF。 */
    rgb_indicator_init(&ind, RGB_ST_ERROR, 1U, 100U, 0U);
    CHECK(rgb_indicator_tick(&ind, 0U) == RGB_COLOR_OFF);
    CHECK(rgb_indicator_tick(&ind, 50U) == RGB_COLOR_OFF);
}

static void test_blink(void)
{
    rgb_indicator_t ind;

    /* 周期 100ms：0..49 亮，50..99 灭，100..149 亮。 */
    rgb_indicator_init(&ind, RGB_ST_DENIED, 1U, 100U, 0U);
    CHECK(rgb_indicator_tick(&ind, 0U) == RGB_COLOR_RED);
    CHECK(rgb_indicator_tick(&ind, 49U) == RGB_COLOR_RED);
    CHECK(rgb_indicator_tick(&ind, 50U) == RGB_COLOR_OFF);
    CHECK(rgb_indicator_tick(&ind, 99U) == RGB_COLOR_OFF);
    CHECK(rgb_indicator_tick(&ind, 100U) == RGB_COLOR_RED);
    CHECK(rgb_indicator_tick(&ind, 149U) == RGB_COLOR_RED);
    CHECK(rgb_indicator_tick(&ind, 150U) == RGB_COLOR_OFF);

    /* set 重置相位起点。 */
    rgb_indicator_set(&ind, RGB_ST_DENIED, 1U, 100U, 1000U);
    CHECK(rgb_indicator_tick(&ind, 1000U) == RGB_COLOR_RED);
    CHECK(rgb_indicator_tick(&ind, 1049U) == RGB_COLOR_RED);
    CHECK(rgb_indicator_tick(&ind, 1050U) == RGB_COLOR_OFF);

    /* 周期 1ms：half=0 视为恒亮（避免除零/无意义闪）。 */
    rgb_indicator_init(&ind, RGB_ST_IDLE, 1U, 1U, 0U);
    CHECK(rgb_indicator_tick(&ind, 0U) == RGB_COLOR_RED);
    CHECK(rgb_indicator_tick(&ind, 1U) == RGB_COLOR_RED);
}

static void test_null(void)
{
    rgb_indicator_t ind;

    rgb_indicator_init(NULL, RGB_ST_IDLE, 0U, 0U, 0U);
    rgb_indicator_set(NULL, RGB_ST_IDLE, 0U, 0U, 0U);
    CHECK(rgb_indicator_tick(NULL, 0U) == RGB_COLOR_OFF);

    /* 回绕：last 接近上限，now 回绕后 elapsed 仍单调。 */
    rgb_indicator_init(&ind, RGB_ST_DENIED, 1U, 100U, 0xFFFFFFF0U);
    CHECK(rgb_indicator_tick(&ind, 0xFFFFFFF0U) == RGB_COLOR_RED);
    CHECK(rgb_indicator_tick(&ind, 0x0000002FU) == RGB_COLOR_OFF); /* elapsed 63 */
}

int main(void)
{
    test_state_color();
    test_steady();
    test_blink();
    test_null();

    printf("test_rgb_indicator: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
