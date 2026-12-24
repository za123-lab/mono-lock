#include <stddef.h>
#include "uart_wake_latency.h"

static uint8_t ring_index(uint8_t offset)
{
    return (uint8_t)(((uint32_t)offset) % UART_WAKE_EVENT_CAP);
}

void uart_wake_latency_init(uart_wake_latency_t *st)
{
    uint32_t i;

    if (st == NULL)
    {
        return;
    }

    for (i = 0U; i < UART_WAKE_EVENT_CAP; i++)
    {
        st->events[i].cycle = 0U;
        st->events[i].tick = 0U;
        st->events[i].source = 0U;
    }
    for (i = 0U; i < UART_WAKE_LATENCY_SAMPLES; i++)
    {
        st->last_rx_cycles[i] = 0U;
        st->last_tx_cycles[i] = 0U;
    }
    st->head = 0U;
    st->count = 0U;
    st->recorded = 0U;
    st->consumed = 0U;
    st->dropped = 0U;
    st->rx_events = 0U;
    st->tx_events = 0U;
    st->max_cycles = 0U;
    st->max_rx_cycles = 0U;
    st->max_tx_cycles = 0U;
    st->max_ticks = 0U;
    st->max_rx_ticks = 0U;
    st->max_tx_ticks = 0U;
    st->last_rx_pos = 0U;
    st->last_tx_pos = 0U;
}

int uart_wake_latency_record(uart_wake_latency_t *st,
                             uint32_t cycle,
                             uint32_t tick,
                             uint8_t source)
{
    uint8_t index;

    if ((st == NULL) ||
        ((source != UART_WAKE_SOURCE_RX) && (source != UART_WAKE_SOURCE_TX)))
    {
        if (st != NULL)
        {
            st->dropped++;
        }
        return 0;
    }

    if (st->count >= UART_WAKE_EVENT_CAP)
    {
        st->dropped++;
        return 0;
    }

    index = ring_index((uint8_t)(st->head + st->count));
    st->events[index].cycle = cycle;
    st->events[index].tick = tick;
    st->events[index].source = source;
    st->count++;
    st->recorded++;
    return 1;
}

uint32_t uart_wake_latency_consume(uart_wake_latency_t *st,
                                   uint32_t now_cycle,
                                   uint32_t now_tick,
                                   uint32_t *rx_count,
                                   uint32_t *tx_count)
{
    uint32_t total = 0U;
    uint32_t rx = 0U;
    uint32_t tx = 0U;

    if (st == NULL)
    {
        if (rx_count != NULL)
        {
            *rx_count = 0U;
        }
        if (tx_count != NULL)
        {
            *tx_count = 0U;
        }
        return 0U;
    }

    while (st->count > 0U)
    {
        uart_wake_event_t ev = st->events[st->head];
        uint32_t lat_cycle = now_cycle - ev.cycle;
        uint32_t lat_tick = now_tick - ev.tick;

        st->head = ring_index((uint8_t)(st->head + 1U));
        st->count--;
        st->consumed++;
        total++;

        if (lat_cycle > st->max_cycles)
        {
            st->max_cycles = lat_cycle;
        }
        if (lat_tick > st->max_ticks)
        {
            st->max_ticks = lat_tick;
        }

        if (ev.source == UART_WAKE_SOURCE_RX)
        {
            rx++;
            st->last_rx_cycles[st->last_rx_pos % UART_WAKE_LATENCY_SAMPLES] = lat_cycle;
            st->last_rx_pos = (uint8_t)(st->last_rx_pos + 1U);
            if (lat_cycle > st->max_rx_cycles)
            {
                st->max_rx_cycles = lat_cycle;
            }
            if (lat_tick > st->max_rx_ticks)
            {
                st->max_rx_ticks = lat_tick;
            }
        }
        else
        {
            tx++;
            st->last_tx_cycles[st->last_tx_pos % UART_WAKE_LATENCY_SAMPLES] = lat_cycle;
            st->last_tx_pos = (uint8_t)(st->last_tx_pos + 1U);
            if (lat_cycle > st->max_tx_cycles)
            {
                st->max_tx_cycles = lat_cycle;
            }
            if (lat_tick > st->max_tx_ticks)
            {
                st->max_tx_ticks = lat_tick;
            }
        }
    }

    st->rx_events += rx;
    st->tx_events += tx;

    if (rx_count != NULL)
    {
        *rx_count = rx;
    }
    if (tx_count != NULL)
    {
        *tx_count = tx;
    }
    return total;
}
