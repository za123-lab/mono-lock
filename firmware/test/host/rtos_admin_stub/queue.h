#ifndef QUEUE_H
#define QUEUE_H

#include "FreeRTOS.h"

/* 单线程主机替身：静态环形队列，用于验证 rtos_admin.c 的入队/完成语义。 */
typedef struct
{
    uint8_t *storage;
    uint32_t item_size;
    uint32_t capacity;
    uint32_t head;
    uint32_t count;
} StaticQueue_t;

typedef StaticQueue_t *QueueHandle_t;

static inline QueueHandle_t xQueueCreateStatic(UBaseType_t len, UBaseType_t item_size,
                                               uint8_t *storage, StaticQueue_t *q)
{
    if ((q == NULL) || (storage == NULL) || (len == 0u) || (item_size == 0u))
    {
        return NULL;
    }
    memset(q, 0, sizeof(*q));
    q->storage = storage;
    q->item_size = (uint32_t)item_size;
    q->capacity = (uint32_t)len;
    return q;
}

static inline BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks)
{
    uint32_t idx;

    (void)ticks;
    if ((q == NULL) || (item == NULL) || (q->count >= q->capacity))
    {
        return pdFALSE;
    }
    idx = (q->head + q->count) % q->capacity;
    memcpy(&q->storage[idx * q->item_size], item, q->item_size);
    q->count++;
    return pdPASS;
}

static inline BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks)
{
    (void)ticks;
    if ((q == NULL) || (item == NULL) || (q->count == 0u))
    {
        return pdFALSE;
    }
    memcpy(item, &q->storage[q->head * q->item_size], q->item_size);
    q->head = (q->head + 1u) % q->capacity;
    q->count--;
    return pdPASS;
}

#endif
