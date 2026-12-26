#ifndef TASK_H
#define TASK_H

#include "FreeRTOS.h"

typedef void *TaskHandle_t;

extern volatile uint32_t g_stub_notify_count;

static inline BaseType_t xTaskNotifyGive(TaskHandle_t task)
{
    (void)task;
    g_stub_notify_count++;
    return pdPASS;
}

#endif
