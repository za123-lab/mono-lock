/*
 * test_uart_rx_account.c — USART1 RX 循环 DMA 分段记账主机测试（gcc）。
 * 覆盖 5/32/63/64/65/128/197 字节整圈、多个 IDLE 分段、半传输迟到、参数非法与重init。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "uart_rx_account.h"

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

static uart_rx_account_delta_t push(uart_rx_account_t *st, uart_rx_seg_t seg, uint16_t pos)
{
    return uart_rx_account_push(st, seg, pos);
}

static void test_sizes(void)
{
    uart_rx_account_t st;
    uart_rx_account_delta_t d;

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_IDLE, 0U).bytes == 0U);
    CHECK(st.bytes == 0U);

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_IDLE, 5U).bytes == 5U);
    CHECK(st.bytes == 5U);

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    d = push(&st, UART_RX_SEG_HALF, 32U);
    CHECK(d.bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_IDLE, 63U).bytes == 31U);
    CHECK(st.bytes == 63U);

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_HALF, 32U).bytes == 32U);
    d = push(&st, UART_RX_SEG_FULL, 0U);
    CHECK(d.bytes == 32U);
    d = push(&st, UART_RX_SEG_IDLE, 0U);
    CHECK(d.bytes == 0U);
    CHECK(st.bytes == 64U);
    CHECK(st.half_events == 1U);
    CHECK(st.full_events == 1U);
    CHECK(st.idle_events == 1U);

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_HALF, 32U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_IDLE, 1U).bytes == 1U);
    CHECK(st.bytes == 65U);

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_HALF, 32U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_HALF, 32U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_IDLE, 0U).bytes == 0U);
    CHECK(st.bytes == 128U);
    CHECK(st.half_events == 2U);
    CHECK(st.full_events == 2U);

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_HALF, 32U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_HALF, 32U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_HALF, 32U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_IDLE, 5U).bytes == 5U);
    CHECK(st.bytes == 197U);
    CHECK(st.half_events == 3U);
    CHECK(st.full_events == 3U);
    CHECK(st.idle_events == 1U);
}

static void test_idle_segments_and_stale(void)
{
    uart_rx_account_t st;
    uart_rx_account_delta_t d;

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_IDLE, 5U).bytes == 5U);
    CHECK(push(&st, UART_RX_SEG_IDLE, 5U).bytes == 0U);
    CHECK(push(&st, UART_RX_SEG_IDLE, 15U).bytes == 10U);
    CHECK(st.bytes == 15U);
    CHECK(st.idle_events == 3U);

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_HALF, 32U).bytes == 32U);
    CHECK(push(&st, UART_RX_SEG_IDLE, 32U).bytes == 0U);
    CHECK(st.bytes == 32U);

    /* 先 IDLE 到 40，迟到的 HALF 回调不能重复记账；随后 FULL 补到 64。 */
    CHECK(uart_rx_account_init(&st, 64U) == 1);
    CHECK(push(&st, UART_RX_SEG_IDLE, 40U).bytes == 40U);
    d = push(&st, UART_RX_SEG_HALF, 32U);
    CHECK(d.bytes == 0U);
    CHECK(d.stale == 1U);
    CHECK(st.stale_events == 1U);
    CHECK(st.last_pos == 40U);
    d = push(&st, UART_RX_SEG_FULL, 0U);
    CHECK(d.bytes == 24U);
    CHECK(st.bytes == 64U);

    /* 初始化后可再次清零复用。 */
    CHECK(uart_rx_account_init(&st, 128U) == 1);
    CHECK(st.bytes == 0U);
    CHECK(st.last_pos == 0U);
    CHECK(st.half_events == 0U);
    CHECK(st.full_events == 0U);
    CHECK(st.stale_events == 0U);
    CHECK(push(&st, UART_RX_SEG_HALF, 64U).bytes == 64U);
    CHECK(st.bytes == 64U);
}

static void test_invalid(void)
{
    uart_rx_account_t st;
    uart_rx_account_delta_t d;
    uart_rx_account_t saved;

    CHECK(uart_rx_account_init(NULL, 64U) == 0);
    CHECK(uart_rx_account_init(&st, 0U) == 0);
    CHECK(uart_rx_account_init(&st, 2U) == 0);
    CHECK(uart_rx_account_init(&st, 3U) == 0);
    CHECK(uart_rx_account_init(&st, 5U) == 0);
    CHECK(uart_rx_account_init(&st, 4U) == 1);

    d = uart_rx_account_push(NULL, UART_RX_SEG_IDLE, 0U);
    CHECK(d.invalid == 1U);
    CHECK(d.bytes == 0U);

    CHECK(uart_rx_account_init(&st, 64U) == 1);
    saved = st;
    d = push(&st, UART_RX_SEG_IDLE, 64U);
    CHECK(d.invalid == 1U);
    CHECK(st.invalid_events == 1U);
    CHECK(memcmp(&st.bytes, &saved.bytes, sizeof(uint32_t)) == 0);
    CHECK(st.last_pos == 0U);

    d = push(&st, UART_RX_SEG_HALF, 0U);
    CHECK(d.invalid == 1U);
    d = push(&st, UART_RX_SEG_FULL, 32U);
    CHECK(d.invalid == 1U);
    CHECK(st.invalid_events == 3U);
    CHECK(st.bytes == 0U);
    CHECK(st.last_pos == 0U);

    d = push(&st, (uart_rx_seg_t)99, 0U);
    CHECK(d.invalid == 1U);
    CHECK(st.invalid_events == 4U);
    CHECK(st.bytes == 0U);
}

/* 256 字节环（实际固件尺寸）：跨圈位置、IDLE 在 0 前后与迟到半圈。 */
static void test_256_ring_boundaries(void)
{
    uart_rx_account_t st;
    uart_rx_account_delta_t d;

    CHECK(uart_rx_account_init(&st, 256U) == 1);
    CHECK(push(&st, UART_RX_SEG_IDLE, 200U).bytes == 200U);
    /* FULL 在 0 表示走完 200→256 的 56 字节，不能按模 0 吞掉。 */
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 56U);
    CHECK(push(&st, UART_RX_SEG_IDLE, 0U).bytes == 0U);
    CHECK(push(&st, UART_RX_SEG_HALF, 128U).bytes == 128U);
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 128U);
    CHECK(st.bytes == 512U);
    CHECK(st.half_events == 1U);
    CHECK(st.full_events == 2U);

    /* 197 字节突发：IDLE 197 → HALF(128) 迟到被拒 → 下一整圈 FULL 的边界只算剩余。 */
    CHECK(uart_rx_account_init(&st, 256U) == 1);
    CHECK(push(&st, UART_RX_SEG_IDLE, 197U).bytes == 197U);
    d = push(&st, UART_RX_SEG_HALF, 128U);
    CHECK(d.stale == 1U);
    CHECK(d.bytes == 0U);
    CHECK(st.bytes == 197U);
    CHECK(push(&st, UART_RX_SEG_FULL, 0U).bytes == 59U);
    CHECK(st.bytes == 256U);
    CHECK(st.stale_events == 1U);
}

int main(void)
{
    test_sizes();
    test_idle_segments_and_stale();
    test_invalid();
    test_256_ring_boundaries();

    printf("test_uart_rx_account: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
