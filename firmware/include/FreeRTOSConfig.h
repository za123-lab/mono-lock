#ifndef FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H

/*
 * FreeRTOS 配置 —— GEC-M4 / STM32F407ZET6
 * 目标工程：firmware/mdk/lock.uvprojx（目标 Lock_F407ZE，Keil MDK ARMCC5）
 * 内核：FreeRTOS-Kernel V11.3.3（提交 89592801dd8b73329a7583719b7e3567b50910e5）
 * 端口：portable/RVDS/ARM_CM4F（Cortex-M4F）
 * 依据：docs/14-FreeRTOS接入规范.md §2.1 配置基线。
 *
 * 时钟分工：SysTick 专供内核 tick；HAL 1ms 时基改由 TIM6 提供（见 bsp_hal_timebase.c）。
 */

/* SystemCoreClock 由 system_stm32f4xx.c 定义，在 SystemInit 配置 168MHz 后有效。 */
extern uint32_t SystemCoreClock;

/* ---- 调度行为 ---- */
#define configUSE_PREEMPTION                       1
#define configUSE_TIME_SLICING                     1
#define configUSE_PORT_OPTIMISED_TASK_SELECTION    0

#define configCPU_CLOCK_HZ                         ( SystemCoreClock )
#define configTICK_RATE_HZ                         ( 1000 )
#define configMAX_PRIORITIES                       ( 8 )
#define configMINIMAL_STACK_SIZE                   ( 256 )
#define configMAX_TASK_NAME_LEN                    ( 16 )
#define configTICK_TYPE_WIDTH_IN_BITS              TICK_TYPE_WIDTH_32_BITS
#define configUSE_TICKLESS_IDLE                    0
#define configIDLE_SHOULD_YIELD                    1

/* ---- 同步原语 ---- */
#define configUSE_MUTEXES                          1
#define configUSE_RECURSIVE_MUTEXES                1
#define configUSE_COUNTING_SEMAPHORES              1
#define configUSE_TASK_NOTIFICATIONS               1
#define configTASK_NOTIFICATION_ARRAY_ENTRIES      1
#define configUSE_QUEUE_SETS                       0
#define configQUEUE_REGISTRY_SIZE                  0

/* 首版不启动软件定时器任务（docs/14 §2.1）。 */
#define configUSE_TIMERS                           0

/* ---- 内存分配：全部静态 ---- */
#define configSUPPORT_STATIC_ALLOCATION            1
#define configSUPPORT_DYNAMIC_ALLOCATION           0
#define configKERNEL_PROVIDED_STATIC_MEMORY        1

/* ---- 钩子（首版不启用）---- */
#define configUSE_IDLE_HOOK                        0
#define configUSE_TICK_HOOK                        0
#define configUSE_MALLOC_FAILED_HOOK               0
#define configUSE_DAEMON_TASK_STARTUP_HOOK         0

/* ---- 栈溢出与处理函数安装检查 ---- */
#define configCHECK_FOR_STACK_OVERFLOW             2
#define configCHECK_HANDLER_INSTALLATION           1

/* ---- 统计/跟踪（首版关闭）---- */
#define configGENERATE_RUN_TIME_STATS              0
#define configUSE_TRACE_FACILITY                   0
#define configUSE_STATS_FORMATTING_FUNCTIONS       0

/* ---- 其它 ---- */
#define configUSE_CO_ROUTINES                      0
#define configMAX_CO_ROUTINE_PRIORITIES            1
#define configUSE_NEWLIB_REENTRANT                 0
#define configENABLE_BACKWARD_COMPATIBILITY        0
#define configNUM_THREAD_LOCAL_STORAGE_POINTERS    0

/* ---- 中断优先级（NVIC_PRIORITYGROUP_4：4 位抢占、0 位子优先级）----
 * 数字越小越紧急；内核 SysTick/PendSV 设为最低 15。
 * configMAX_SYSCALL_INTERRUPT_PRIORITY=0x50 表示优先级数值 >=5 的中断才可调用 FreeRTOS API。 */
#define configPRIO_BITS                            4
#define configKERNEL_INTERRUPT_PRIORITY            ( 15 << ( 8 - configPRIO_BITS ) )  /* 0xF0 */
#define configMAX_SYSCALL_INTERRUPT_PRIORITY       ( 5  << ( 8 - configPRIO_BITS ) )  /* 0x50 */

/* ---- 需要保留的内核 API ---- */
#define INCLUDE_vTaskPrioritySet                   1
#define INCLUDE_uxTaskPriorityGet                  1
#define INCLUDE_vTaskDelete                        1
#define INCLUDE_vTaskSuspend                       1
#define INCLUDE_xTaskDelayUntil                    1
#define INCLUDE_vTaskDelay                         1
#define INCLUDE_xTaskGetSchedulerState             1
#define INCLUDE_xTaskGetCurrentTaskHandle          1
#define INCLUDE_uxTaskGetStackHighWaterMark        1
#define INCLUDE_xTaskGetIdleTaskHandle             0
#define INCLUDE_xTaskResumeFromISR                 1

/* ---- 内核异常入口直接映射到移植层（避免重复定义包装器）----
 * 启动文件 startup_stm32f40_41xxx.s 提供同名弱向量，此处由端口强定义覆盖。 */
#define vPortSVCHandler                            SVC_Handler
#define xPortPendSVHandler                         PendSV_Handler
#define xPortSysTickHandler                        SysTick_Handler

/* ---- 断言：失败进入独立故障路径记录并停机（实现见 rtos_hooks.c）---- */
void vAssertCalled( const char * pcFile, unsigned long ulLine );
#define configASSERT( x ) \
    if( ( x ) == 0 ) { vAssertCalled( __FILE__, __LINE__ ); }

#endif /* FREERTOS_CONFIG_H */
