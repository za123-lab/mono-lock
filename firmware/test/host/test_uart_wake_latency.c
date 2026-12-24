/*
 * test_uart_wake_latency.c — USART1 唤醒时延环形记录主机测试（gcc）。
 * 覆盖 RX/TX 分离、DWT 周期/tick 回绕、容量满丢弃、环回绕、空队列与非法参数。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "uart_wake_latency.h"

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

static void test_basic_and_source(void)
{
    uart_wake_latency_t st;
    uint32_t rx = 99U;
    uint32_t tx = 99U;

    memset(&st, 0xA5, sizeof(st));
    uart_wake_latency_init(&st);
    CHECK(st.recorded == 0U);
    CHECK(st.consumed == 0U);
    CHECK(st.count == 0U);
    CHECK(uart_wake_latency_consume(&st, 10U, 1U, &rx, &tx) == 0U);
    CHECK(rx == 0U);
    CHECK(tx == 0U);

    CHECK(uart_wake_latency_record(&st, 100U, 10U, UART_WAKE_SOURCE_RX) == 1);
    CHECK(uart_wake_latency_record(&st, 200U, 20U, UART_WAKE_SOURCE_TX) == 1);
    CHECK(st.count == 2U);
    CHECK(st.recorded == 2U);

    CHECK(uart_wake_latency_consume(&st, 260U, 22U, &rx, &tx) == 2U);
    CHECK(rx == 1U);
    CHECK(tx == 1U);
    CHECK(st.consumed == 2U);
    CHECK(st.count == 0U);
    CHECK(st.max_cycles == 160U);
    CHECK(st.max_rx_cycles == 160U);
    CHECK(st.max_tx_cycles == 60U);
    CHECK(st.max_ticks == 12U);
    CHECK(st.max_rx_ticks == 12U);
    CHECK(st.max_tx_ticks == 2U);
    CHECK(st.rx_events == 1U);
    CHECK(st.tx_events == 1U);
    /* 逐次样本：本次 RX=160、TX=60 周期分别落入各自环形槽。 */
    CHECK(st.last_rx_cycles[0] == 160U);
    CHECK(st.last_tx_cycles[0] == 60U);
    CHECK(st.last_rx_pos == 1U);
    CHECK(st.last_tx_pos == 1U);

    /* 再消费空队列不改最大值。 */
    CHECK(uart_wake_latency_consume(&st, 1000U, 100U, &rx, &tx) == 0U);
    CHECK(rx == 0U);
    CHECK(tx == 0U);
    CHECK(st.max_cycles == 160U);

    /* NULL 输出参数仍可消费。 */
    CHECK(uart_wake_latency_record(&st, 300U, 30U, UART_WAKE_SOURCE_RX) == 1);
    CHECK(uart_wake_latency_consume(&st, 310U, 31U, NULL, NULL) == 1U);
    CHECK(st.max_cycles == 160U);
    CHECK(st.max_ticks == 12U);
    CHECK(st.last_rx_cycles[1] == 10U);
    CHECK(st.last_rx_pos == 2U);
}

static void test_wrap(void)
{
    uart_wake_latency_t st;
    uint32_t rx;
    uint32_t tx;

    uart_wake_latency_init(&st);
    CHECK(uart_wake_latency_record(&st, 0xFFFFFFF0U, 0xFFFFFFFEU, UART_WAKE_SOURCE_TX) == 1);
    CHECK(uart_wake_latency_consume(&st, 0x00000010U, 1U, &rx, &tx) == 1U);
    CHECK(rx == 0U);
    CHECK(tx == 1U);
    CHECK(st.max_cycles == 32U);
    CHECK(st.max_tx_cycles == 32U);
    CHECK(st.max_ticks == 3U);
    CHECK(st.max_tx_ticks == 3U);

    /* DWT/tick 32 位回绕后仍按无符号差计算，不应出现巨大假时延。 */
    uart_wake_latency_init(&st);
    CHECK(uart_wake_latency_record(&st, 0xFFFFFFFFU, 0xFFFFFFFFU, UART_WAKE_SOURCE_RX) == 1);
    CHECK(uart_wake_latency_consume(&st, 0U, 0U, &rx, &tx) == 1U);
    CHECK(st.max_cycles == 1U);
    CHECK(st.max_ticks == 1U);
}

static void test_capacity_and_invalid(void)
{
    uart_wake_latency_t st;
    uint32_t i;
    uint32_t rx;
    uint32_t tx;

    uart_wake_latency_init(&st);
    for (i = 0U; i < UART_WAKE_EVENT_CAP; i++)
    {
        CHECK(uart_wake_latency_record(&st, i, i, UART_WAKE_SOURCE_RX) == 1);
    }
    CHECK(st.count == UART_WAKE_EVENT_CAP);
    CHECK(st.recorded == UART_WAKE_EVENT_CAP);
    CHECK(st.dropped == 0U);
    CHECK(uart_wake_latency_record(&st, 100U, 100U, UART_WAKE_SOURCE_TX) == 0);
    CHECK(uart_wake_latency_record(&st, 101U, 101U, UART_WAKE_SOURCE_RX) == 0);
    CHECK(st.dropped == 2U);
    CHECK(st.recorded == UART_WAKE_EVENT_CAP);

    CHECK(uart_wake_latency_consume(&st, 1000U, 1000U, &rx, &tx) == UART_WAKE_EVENT_CAP);
    CHECK(rx == UART_WAKE_EVENT_CAP);
    CHECK(tx == 0U);
    CHECK(st.count == 0U);
    CHECK(st.consumed == UART_WAKE_EVENT_CAP);
    CHECK(st.dropped == 2U);

    /* 环回绕后还能再次写入和消费。 */
    CHECK(uart_wake_latency_record(&st, 2000U, 2000U, UART_WAKE_SOURCE_TX) == 1);
    CHECK(uart_wake_latency_consume(&st, 2050U, 2002U, &rx, &tx) == 1U);
    CHECK(rx == 0U);
    CHECK(tx == 1U);
    CHECK(st.max_tx_cycles == 50U);
    CHECK(st.max_tx_ticks == 2U);

    CHECK(uart_wake_latency_record(NULL, 0U, 0U, UART_WAKE_SOURCE_RX) == 0);
    CHECK(uart_wake_latency_record(&st, 10U, 10U, 9U) == 0);
    CHECK(st.dropped == 3U);
    CHECK(uart_wake_latency_consume(NULL, 0U, 0U, &rx, &tx) == 0U);
    CHECK(rx == 0U);
    CHECK(tx == 0U);
    uart_wake_latency_init(NULL);
}

/* 逐次样本环形覆盖：第 9 个样本应覆盖槽 0，且不改变最大值统计。 */
static void test_last_samples_ring(void)
{
    uart_wake_latency_t st;
    uint32_t i;
    uint32_t rx;
    uint32_t tx;

    uart_wake_latency_init(&st);
    for (i = 0U; i < (UART_WAKE_LATENCY_SAMPLES + 1U); i++)
    {
        CHECK(uart_wake_latency_record(&st, 100U + i, i, UART_WAKE_SOURCE_TX) == 1);
        CHECK(uart_wake_latency_consume(&st, 300U + 2U * i, i + 1U, &rx, &tx) == 1U);
    }
    /* pos 为 uint8_t 写计数，访问数组时才取模。 */
    CHECK(st.last_tx_pos == UART_WAKE_LATENCY_SAMPLES + 1U);
    CHECK(st.last_tx_pos % UART_WAKE_LATENCY_SAMPLES == 1U);
    CHECK(st.last_tx_cycles[0] == 208U);   /* 第 9 个事件覆盖槽 0 */
    CHECK(st.last_tx_cycles[1] == 201U);
    CHECK(st.last_tx_cycles[UART_WAKE_LATENCY_SAMPLES - 1U] == 207U);
    CHECK(st.max_tx_cycles == 208U);
    CHECK(st.tx_events == (UART_WAKE_LATENCY_SAMPLES + 1U));
    CHECK(st.last_rx_pos == 0U);
}

int main(void)
{
    test_basic_and_source();
    test_wrap();
    test_capacity_and_invalid();
    test_last_samples_ring();

    printf("test_uart_wake_latency: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
