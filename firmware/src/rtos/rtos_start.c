/*
 * RT1 最小 FreeRTOS 系统 + H1 接入点。
 *
 * RT1 收尾：同一次 tick 判断并撤销到期输出，受 200ms 上限与处理前重查约束，消除无符号下溢；
 * 独立出队计数 g_q_recv 可核对在途。任务：Lock(7)/Health(6)/Event(4) + H1 Uart/Input。
 * 输出（默认）：LED0=锁定空闲常亮，LED1=模拟开锁输出（5s 撤销，期内重复不续期）；
 * 集成构建按 docs/03：D1/PF9 留给配网指示灯、D2/PF10 熄灭，锁态由外接 RGB 指示。
 */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "stm32f4xx_hal.h"
#include "rtos_app.h"
#include "h1_io.h"
#include "lock_wait.h"
#include "board_pins.h"

#if defined(M2_RFID) || defined(LOCK_INTEG)
#include "bus_spi.h"
#endif

#define LOCK_TASK_PRIO       ( 7 )
#define HEALTH_TASK_PRIO     ( 6 )
#define EVENT_TASK_PRIO      ( 4 )

#define LOCK_STACK_WORDS     ( 512 )
#define HEALTH_STACK_WORDS   ( 256 )
#define EVENT_STACK_WORDS    ( 512 )

#define INPUT_QUEUE_LEN      ( 16 )
#define OUTPUT_HOLD_MS       ( 5000 )
#define EVENT_PERIOD_MS      ( 3000 )
#define LOCK_MAX_WAIT_MS     ( 200 )  /* 健康期限上限：即便输出活动也每 200ms 醒一次 */

/* ---- 观测全局 ---- */
volatile uint32_t g_fw_heartbeat;
volatile uint32_t g_lock_cycle;
volatile uint32_t g_health_count;
volatile uint32_t g_hal_tick_snapshot;
volatile uint32_t g_kernel_tick_snapshot;
volatile uint32_t g_event_sent;
volatile uint32_t g_out_accepted;
volatile uint32_t g_out_applied;
volatile uint32_t g_out_revoked;
volatile uint32_t g_out_dup_ignored;
volatile uint32_t g_q_sent_ok;
volatile uint32_t g_q_sent_fail;
volatile uint32_t g_q_recv;

/* ---- 静态对象 ---- */
static StaticTask_t      s_lock_tcb;
static StaticTask_t      s_health_tcb;
static StaticTask_t      s_event_tcb;
static StackType_t       s_lock_stack[LOCK_STACK_WORDS];
static StackType_t       s_health_stack[HEALTH_STACK_WORDS];
static StackType_t       s_event_stack[EVENT_STACK_WORDS];

static StaticQueue_t     s_input_queue_struct;
static uint8_t           s_input_queue_storage[INPUT_QUEUE_LEN * sizeof(app_event_t)];
static QueueHandle_t     s_input_queue;
static TaskHandle_t      s_lock_handle;

static int               s_out_active;
static uint32_t          s_out_deadline; /* 内核 tick */

static void lock_task( void * arg );
static void health_task( void * arg );
static void event_task( void * arg );

/* 用“同一次 now”判断并撤销到期输出（过期立即撤销，读一次 tick）。 */
static void output_revoke_at( uint32_t now )
{
    if( ( s_out_active != 0 ) && ( lock_wait_expired( now, s_out_deadline ) != 0 ) )
    {
        s_out_active = 0;
#ifndef LOCK_INTEG
        /* 集成版 D1/PF9 预留给 07 配网指示灯、D2/PF10 熄灭备用；锁态由外接 RGB 指示。 */
        board_led_set( 1, 0 ); /* LED1 灭 */
        board_led_set( 0, 1 ); /* LED0 亮：锁定空闲 */
#endif
        g_out_revoked++;
    }
}

void rtos_app_start( void )
{
    TaskHandle_t h_health;
    TaskHandle_t h_event;

    s_input_queue = xQueueCreateStatic( INPUT_QUEUE_LEN, sizeof( app_event_t ),
                                        s_input_queue_storage, &s_input_queue_struct );
    s_lock_handle = xTaskCreateStatic( lock_task, "Lock", LOCK_STACK_WORDS, NULL,
                                       LOCK_TASK_PRIO, s_lock_stack, &s_lock_tcb );
    h_health = xTaskCreateStatic( health_task, "Health", HEALTH_STACK_WORDS, NULL,
                                  HEALTH_TASK_PRIO, s_health_stack, &s_health_tcb );
    h_event = xTaskCreateStatic( event_task, "Event", EVENT_STACK_WORDS, NULL,
                                 EVENT_TASK_PRIO, s_event_stack, &s_event_tcb );

    if( ( s_input_queue == NULL ) || ( s_lock_handle == NULL ) ||
        ( h_health == NULL ) || ( h_event == NULL ) )
    {
        vAssertCalled( __FILE__, __LINE__ );
    }

    /* 创建 H1 任务（Uart/Input），须在启动调度器前。 */
    h1_start();

#if defined(M2_RFID) || defined(LOCK_INTEG)
    /* RFID/集成构建：创建 SPI1 Bus 任务（唯一事务调度者）与队列。 */
    if( bus_spi_start() != 0 )
    {
        vAssertCalled( __FILE__, __LINE__ );
    }
#endif

    /*
     * 阶段1/2 已在调度前完成；进入调度器前将 HAL tick 原点与内核 tick 零点对齐，
     * 避免启动前校准耗时让调度后两计数始终带固定绝对偏移。
     */
    bsp_hal_timebase_reset_tick();

    vTaskStartScheduler();

    vAssertCalled( __FILE__, __LINE__ );
    for( ;; )
    {
    }
}

#ifdef LOCK_INTEG
/* 集成镜像外部触发一次模拟开锁：推入输入队列并唤醒 Lock 任务（替代已关闭的合成事件源）。
 * 认证成功时由 lock_integ 调用；Lock 任务据此点亮 LED1 并在 5 s 后自动回锁。返回 1=入队成功。 */
int rtos_app_notify_unlock( uint32_t src )
{
    app_event_t evt;

    evt.id = ++g_event_sent;
    evt.kind = ( src == 0u ) ? 2u : src;
    if( s_input_queue == NULL )
    {
        return 0;
    }
    if( xQueueSend( s_input_queue, &evt, 0 ) == pdPASS )
    {
        g_q_sent_ok++;
        if( s_lock_handle != NULL )
        {
            ( void ) xTaskNotifyGive( s_lock_handle );
        }
        return 1;
    }
    g_q_sent_fail++;
    return 0;
}
#endif /* LOCK_INTEG */

static void lock_task( void * arg )
{
    uint32_t ulNotifyValue = 0U;
    uint32_t now;
    uint32_t wait;
    app_event_t evt;

    ( void ) arg;

#ifndef LOCK_INTEG
    board_led_set( 0, 1 );
    board_led_set( 1, 0 );
#endif

    for( ;; )
    {
        now = ( uint32_t ) xTaskGetTickCount();
        output_revoke_at( now ); /* 到期优先撤销 */

        if( s_out_active != 0 )
        {
            /* 剩余按有符号差值计算（过期返回0），并受健康上限裁剪。 */
            wait = lock_wait_ticks( now, s_out_deadline, pdMS_TO_TICKS( LOCK_MAX_WAIT_MS ) );
        }
        else
        {
            wait = pdMS_TO_TICKS( LOCK_MAX_WAIT_MS );
        }

        ( void ) xTaskNotifyWait( 0U, 0xFFFFFFFFU, &ulNotifyValue, wait );

        now = ( uint32_t ) xTaskGetTickCount();
        output_revoke_at( now );

        while( xQueueReceive( s_input_queue, &evt, 0 ) == pdPASS )
        {
            now = ( uint32_t ) xTaskGetTickCount();
            output_revoke_at( now ); /* 每条消息处理前重查期限 */

            g_q_recv++; /* 独立出队计数 */

            if( s_out_active != 0 )
            {
                g_out_dup_ignored++; /* 活动期重复：不续期 */
            }
            else
            {
                s_out_active = 1;
                s_out_deadline = ( uint32_t ) xTaskGetTickCount() + pdMS_TO_TICKS( OUTPUT_HOLD_MS );
#ifndef LOCK_INTEG
                board_led_set( 0, 0 );
                board_led_set( 1, 1 );
#endif
                g_out_accepted++;
                g_out_applied++;
                g_lock_cycle++;
            }
        }

        g_fw_heartbeat++;
    }
}

static void health_task( void * arg )
{
    TickType_t last = xTaskGetTickCount();
    int first = 1;

    ( void ) arg;

    for( ;; )
    {
        vTaskDelayUntil( &last, pdMS_TO_TICKS( 100 ) );

        if( first != 0 )
        {
            /* 阶段3：调度后测量 HAL 与内核各一 tick 的 CPU 周期数（DWT）。 */
            first = 0;
            g_stage3_cpt = clock_probe_hal_cpt( 50U );
            g_stage3_kcpt = clock_probe_kernel_cpt( 50U );
        }

        g_health_count++;
        g_hal_tick_snapshot = ( uint32_t ) HAL_GetTick();
        g_kernel_tick_snapshot = ( uint32_t ) xTaskGetTickCount();
    }
}

static void event_task( void * arg )
{
    TickType_t last = xTaskGetTickCount();
#ifndef LOCK_INTEG
    app_event_t evt;
#endif

    ( void ) arg;

    for( ;; )
    {
        vTaskDelayUntil( &last, pdMS_TO_TICKS( EVENT_PERIOD_MS ) );

#ifndef LOCK_INTEG
        /* 集成镜像关闭合成事件源：开锁只由真实认证触发，避免周期性误开锁。 */
        evt.id = ++g_event_sent;
        evt.kind = 1U;

        if( xQueueSend( s_input_queue, &evt, 0 ) == pdPASS )
        {
            g_q_sent_ok++;
            if( s_lock_handle != NULL )
            {
                ( void ) xTaskNotifyGive( s_lock_handle );
            }
        }
        else
        {
            g_q_sent_fail++;
        }
#endif
    }
}

