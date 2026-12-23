/*
 * FreeRTOS 故障钩子与断言（docs/14 §5）。
 * 调度器意外返回、对象创建失败、断言或栈溢出进入独立故障路径：
 * 置故障标志并停机，等待调试器观察；不做动态分配或复杂处理。
 */
#include "FreeRTOS.h"
#include "task.h"
#include "stm32f4xx_hal.h"
#include "rtos_app.h"

volatile uint32_t g_stack_overflow_count;
volatile uint32_t g_assert_count;

void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
    (void)xTask;
    (void)pcTaskName;
    g_stack_overflow_count++;
    board_leds_off(); /* 故障时先将模拟输出置为无效（LED 全灭） */
    taskDISABLE_INTERRUPTS();
    for (;;)
    {
    }
}

void vAssertCalled(const char *pcFile, unsigned long ulLine)
{
    (void)pcFile;
    (void)ulLine;
    g_assert_count++;
    board_leds_off(); /* 故障时先将模拟输出置为无效（LED 全灭） */
    __disable_irq();
    for (;;)
    {
    }
}
