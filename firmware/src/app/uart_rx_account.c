#include <stddef.h>
#include "uart_rx_account.h"

static void account_clear(uart_rx_account_t *st)
{
    st->last_pos = 0U;
    st->bytes = 0U;
    st->idle_events = 0U;
    st->half_events = 0U;
    st->full_events = 0U;
    st->stale_events = 0U;
    st->invalid_events = 0U;
}

int uart_rx_account_init(uart_rx_account_t *st, uint16_t buf_size)
{
    if ((st == NULL) || (buf_size < 4U) || ((buf_size & 1U) != 0U))
    {
        return 0;
    }

    st->buf_size = buf_size;
    account_clear(st);
    return 1;
}

uart_rx_account_delta_t uart_rx_account_push(uart_rx_account_t *st,
                                             uart_rx_seg_t seg,
                                             uint16_t pos)
{
    uart_rx_account_delta_t delta = {0U, 0U, 0U};
    uint16_t forward;

    if ((st == NULL) || (st->buf_size < 4U) || ((st->buf_size & 1U) != 0U))
    {
        if (st != NULL)
        {
            st->invalid_events++;
        }
        delta.invalid = 1U;
        return delta;
    }

    if (pos >= st->buf_size)
    {
        st->invalid_events++;
        delta.invalid = 1U;
        return delta;
    }

    if ((seg != UART_RX_SEG_IDLE) && (seg != UART_RX_SEG_HALF) && (seg != UART_RX_SEG_FULL))
    {
        st->invalid_events++;
        delta.invalid = 1U;
        return delta;
    }

    if ((seg == UART_RX_SEG_HALF) && (pos != (uint16_t)(st->buf_size / 2U)))
    {
        st->invalid_events++;
        delta.invalid = 1U;
        return delta;
    }

    if ((seg == UART_RX_SEG_FULL) && (pos != 0U))
    {
        st->invalid_events++;
        delta.invalid = 1U;
        return delta;
    }

    if (pos >= st->last_pos)
    {
        forward = (uint16_t)(pos - st->last_pos);
    }
    else
    {
        forward = (uint16_t)(st->buf_size - st->last_pos + pos);
    }

    if (seg == UART_RX_SEG_IDLE)
    {
        st->idle_events++;
        st->last_pos = pos;
        st->bytes += (uint32_t)forward;
        delta.bytes = (uint32_t)forward;
        return delta;
    }

    if (seg == UART_RX_SEG_HALF)
    {
        /*
         * 半传输回调在位置 buf_size/2。若上次 IDLE 已越过该位置（forward 大于
         * 半圈），说明这是被 IDLE 覆盖的迟到回调，不能再加一次；保留 last_pos。
         * 同一位置上的半传输回调也按迟到处理（正常顺序下中间必有一次 FULL）。
         */
        if ((forward == 0U) || ((uint32_t)forward > (uint32_t)(st->buf_size / 2U)))
        {
            st->stale_events++;
            delta.stale = 1U;
            return delta;
        }
        st->half_events++;
    }
    else
    {
        /*
         * 全传输回调在位置 0。上次位置也是 0 时代表恰好走完一圈 buf_size 字节，
         * 不能被模 0 吞掉。
         */
        if (forward == 0U)
        {
            forward = st->buf_size;
        }
        st->full_events++;
    }

    st->last_pos = pos;
    st->bytes += (uint32_t)forward;
    delta.bytes = (uint32_t)forward;
    return delta;
}
