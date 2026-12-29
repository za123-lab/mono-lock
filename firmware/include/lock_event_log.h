#ifndef LOCK_EVENT_LOG_H
#define LOCK_EVENT_LOG_H
#include "lock_event_window.h"
#include "lock_store_w25q.h"

/* Single Input-task writer. The board supplies coordinated SPI callbacks. */
typedef struct {
    const lock_store_w25q_io_t *io;
    uint32_t next;
    uint32_t valid[2];
    uint64_t newest;
    uint8_t ready;
} lock_event_log_t;

int lock_event_log_open(lock_event_log_t *log, const lock_store_w25q_io_t *io,
                        lock_event_window_t *window);
int lock_event_log_append(lock_event_log_t *log, const lock_event_t *event);
#endif
