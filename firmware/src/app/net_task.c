#ifdef LOCK_INTEG
/*
 * net_task.c —— 第 42 轮整机集成：独立 Net 任务（仅 LOCK_INTEG）。
 *
 * 为什么单独成文件：rtos_start.c 的 vAssertCalled(__FILE__, __LINE__) 常量决定默认
 * 构建 HEX（零回归约束）；把 Net 任务静态存储/入口放到本文件，由 h1_start() 既有
 * LOCK_INTEG 块在断言之后调用 rtos_net_start()，不改变 rtos_start.c 行号。
 *
 * 栈：2048 words = 8 KiB（TLS 1.3 握手/ECDSA 与 X.509 校验栈余量），不占用 2 KiB Input 栈。
 * 优先级：2（低于 Input=3/Lock=7/Health=6/Event=4），握手计算不阻塞本地认证与管理。
 */
#include "FreeRTOS.h"
#include "task.h"
#include "net_board_port.h"

#define NET_TASK_PRIO   ( 2U )
#define NET_STACK_WORDS ( 2048U )

static StaticTask_t s_net_tcb;
static StackType_t  s_net_stack[NET_STACK_WORDS];

static void net_task(void *arg)
{
    (void)arg;
    /* 配对配置非法/未配对时 init 返回 -1：不联网、不报成功，保留离线认证。 */
    (void)net_board_port_init();
    for (;;)
    {
        net_board_port_loop((uint32_t)xTaskGetTickCount());
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

int rtos_net_start(void)
{
    return (xTaskCreateStatic(net_task, "Net", NET_STACK_WORDS, NULL,
                              NET_TASK_PRIO, s_net_stack, &s_net_tcb) != NULL) ? 0 : -1;
}
#endif /* LOCK_INTEG */
