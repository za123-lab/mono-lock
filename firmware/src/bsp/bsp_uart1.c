/*
 * USART1（PA9=TX / PA10=RX，AF7，115200 8N1，docs/03 已核）。
 *
 * 两条中断路径：
 *   1) RX：循环 DMA（DMA2 Stream2 Ch4）+ IDLE。DMA 半传输(HT)/全传输(TC) 回调与 USART IDLE
 *      统一交给 uart_rx_account 分段记账（每次只加自上次边界以来的正向字节，整圈不依赖
 *      NDTR 差值）；有新增字节才通知 Uart 任务。IDLE 无新字节只计 idle_events。
 *   2) 心跳 TX：Input 任务每 1000ms 交来一行 fw_heartbeat 文本；BSP 拷入 384 字节静态缓冲，
 *      用 HAL_UART_Transmit_DMA（DMA2 Stream7 Ch4，单次）非阻塞发送。DMA 传输完成中断只清 DMAT
 *      并使能 USART TC 中断；真正完成在 USART1 TC 中断：
 *      USART1_IRQHandler -> HAL_UART_IRQHandler -> HAL_UART_TxCpltCallback。
 *      只有到达该回调才释放缓冲（s_tx_busy=0）、计 g_hb_tx_done，并通知 Uart 任务。
 *      （旧注释“TX DMA 完成中断唤醒任务”不准确：HAL 的 normal 模式 DMA 完成不直接调
 *       TxCpltCallback，唤醒来自随后的 USART1 TC 中断。）
 *   Uart 任务保留 300ms 限时等待：ISR 每次通知把 RX/TX 来源与 DWT CYCCNT/内核 tick 写入
 *   uart_wake_latency 小环形队列，任务唤醒时一次消费并按来源分别累计最大周期时延；若任务
 *   一次等待收到多次通知，xTaskNotifyWait 返回合并计数并记入 merged_count。无通知记超时对照。
 *
 * 并发约定见 rtos_stats.h：
 *   - s_tx_busy 标记一帧已占用 s_tx_buf（从启动 DMA 到 TC 完成、错误或中止结束）。
 *   - 任务侧 send/service/consume 用 taskENTER_CRITICAL()/taskEXIT_CRITICAL() 包住状态与计数操作；
 *     USART1/DMA2 的 ISR 优先级为 6（>= configMAX_SYSCALL_INTERRUPT_PRIORITY 0x50），
 *     被 BASEPRI 屏蔽，因此不会看到半提交的“状态 + HAL 启动 + 接受计数”。
 *     RX 记账 s_rx_account 与唤醒环形队列 s_wake_latency 的 ISR 写者同为优先级 6，互相不抢占；
 *     任务只在其临界区内消费/复位，ISR 不会插入。
 *   - ISR 内不打印、不解析、不阻塞、不调用 HAL 阻塞 API；只计数/置标志/FromISR 通知。
 *     出错的 RX 恢复由 Uart 任务调用 bsp_uart1_service() 在任务上下文完成。
 *   - 若连续 3 次心跳（约 3s）都因上一帧未完成而跳过，任务调用 HAL_UART_AbortTransmit_IT
 *     请求非阻塞中止（g_uart_tx_abort_count++）；在 HAL_UART_AbortTransmitCpltCallback 中
 *     释放缓冲并把该在途帧计入 g_hb_tx_failed（不计 done）。中止期间不会覆盖在途缓冲。
 */
#include <string.h>
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "h1_io.h"
#include "uart_rx_account.h"
#include "uart_wake_latency.h"

#define UART1_RX_BUF_SIZE            256U   /* 循环 DMA 环；64→256 覆盖 197 字节突发且保留半/全边界 */
#define UART1_TX_BUF_SIZE            384U   /* = FW_HEARTBEAT_LINE_MAX；最长心跳 351 字节 */
#define UART1_TX_ABORT_SKIP_STREAK   3U     /* 连续 3 次忙碌跳过（约 3s）后请求中止 */

UART_HandleTypeDef huart1;
DMA_HandleTypeDef  hdma_usart1_rx;
DMA_HandleTypeDef  hdma_usart1_tx;

static uint8_t  s_rx_buf[UART1_RX_BUF_SIZE];
static uart_rx_account_t s_rx_account;
static uart_wake_latency_t s_wake_latency;
static uint8_t  s_tx_buf[UART1_TX_BUF_SIZE];

/* 心跳 TX 状态：任务与 ISR 共用的状态机（写入均受任务临界区或 ISR 优先级保护）。 */
static volatile uint8_t s_tx_busy;          /* 1 = 一帧占用缓冲（已启动或在途） */
static volatile uint8_t s_tx_abort_req;     /* 1 = 已请求 TX 中止，等待中止完成回调 */
static uint32_t s_tx_skip_streak;           /* 仅 Input 任务写：连续忙碌跳过次数 */
static volatile uint8_t s_rx_restart_pending; /* ISR 置 1：RX 被 HAL 停止，待任务恢复 */

volatile uint32_t g_uart_isr_count;
volatile uint32_t g_uart_bytes;
volatile uint32_t g_uart_wake_count;
volatile uint32_t g_uart_timeout_count;
volatile uint32_t g_uart_wake_latency_max;
volatile uint32_t g_uart_isr_tick;
volatile uint32_t g_loop_tx_count;

volatile uint32_t g_uart_isr_rx_count;
volatile uint32_t g_uart_isr_tx_count;
volatile uint32_t g_hb_tx_accepted;
volatile uint32_t g_hb_tx_done;
volatile uint32_t g_hb_tx_skipped;
volatile uint32_t g_hb_tx_failed;
volatile uint32_t g_uart_error_count;
volatile uint32_t g_uart_rx_error_count;
volatile uint32_t g_uart_tx_error_count;
volatile uint32_t g_uart_tx_abort_count;

volatile uint32_t g_uart_rx_dma_half_count;
volatile uint32_t g_uart_rx_dma_full_count;
volatile uint32_t g_uart_rx_idle_count;
volatile uint32_t g_uart_rx_recovery_count;
volatile uint32_t g_uart_rx_stale_count;
volatile uint32_t g_uart_rx_invalid_count;
volatile uint32_t g_uart_notify_merged_count;
volatile uint32_t g_uart_notify_dropped_count;
volatile uint32_t g_uart_wake_event_rx_count;
volatile uint32_t g_uart_wake_event_tx_count;
volatile uint32_t g_uart_wake_latency_max_rx;
volatile uint32_t g_uart_wake_latency_max_tx;
volatile uint32_t g_uart_wake_latency_max_ticks;
/* 逐次时延样本（最近 8 次已消费事件，环写；索引 pos = 下一个写入位置）。 */
volatile uint32_t g_uart_wake_lat_rx_last[UART_WAKE_LATENCY_SAMPLES];
volatile uint32_t g_uart_wake_lat_tx_last[UART_WAKE_LATENCY_SAMPLES];
volatile uint32_t g_uart_wake_lat_rx_pos;
volatile uint32_t g_uart_wake_lat_tx_pos;

extern TaskHandle_t g_uart_task_handle;
extern void vAssertCalled(const char *pcFile, unsigned long ulLine);

static void rx_account_reset(void)
{
    if (uart_rx_account_init(&s_rx_account, (uint16_t)UART1_RX_BUF_SIZE) == 0)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
}

/* ISR 通知任务：先记唤醒事件（DWT 周期 + 内核 tick + 来源），再 FromISR 通知。 */
static BaseType_t notify_task_from_isr(uint8_t source)
{
    BaseType_t woken = pdFALSE;
    uint32_t tick = (uint32_t)xTaskGetTickCountFromISR();
    uint32_t cycle = (uint32_t)DWT->CYCCNT;

    g_uart_isr_tick = tick; /* 兼容旧探针：最近一次通知 tick，不再用于时延 */

    if (g_uart_task_handle != NULL)
    {
        (void)uart_wake_latency_record(&s_wake_latency, cycle, tick, source);
        g_uart_notify_dropped_count = s_wake_latency.dropped;
        vTaskNotifyGiveFromISR(g_uart_task_handle, &woken);
    }
    return woken;
}

/*
 * 统一 RX 分段记账入口（仅 USART1_IRQHandler / DMA2_Stream2 回调，同优先级 6 串行）。
 * 先按事件类型计回调次数，再推进纯 C 记账器；只有有效新增字节才累加 isrrx/isr/bytes 并通知。
 * 参数非法或迟到半圈事件只计 stale/invalid，不重复加字节、不通知。
 */
static BaseType_t rx_account_event(uart_rx_seg_t seg, uint16_t pos)
{
    uart_rx_account_delta_t delta;

    if (seg == UART_RX_SEG_HALF)
    {
        g_uart_rx_dma_half_count++;
    }
    else if (seg == UART_RX_SEG_FULL)
    {
        g_uart_rx_dma_full_count++;
    }
    else
    {
        g_uart_rx_idle_count++;
    }

    delta = uart_rx_account_push(&s_rx_account, seg, pos);
    if (delta.invalid != 0U)
    {
        g_uart_rx_invalid_count++;
        return pdFALSE;
    }
    if (delta.stale != 0U)
    {
        g_uart_rx_stale_count++;
        return pdFALSE;
    }
    if (delta.bytes == 0U)
    {
        return pdFALSE;
    }

    g_uart_isr_rx_count++;
    g_uart_isr_count++;
    g_uart_bytes += delta.bytes;
    return notify_task_from_isr(UART_WAKE_SOURCE_RX);
}

void bsp_uart1_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_USART1_CLK_ENABLE();
    __HAL_RCC_DMA2_CLK_ENABLE();

    gpio.Pin = GPIO_PIN_9 | GPIO_PIN_10;
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF7_USART1;
    HAL_GPIO_Init(GPIOA, &gpio);

    huart1.Instance = USART1;
    huart1.Init.BaudRate = 115200U;
    huart1.Init.WordLength = UART_WORDLENGTH_8B;
    huart1.Init.StopBits = UART_STOPBITS_1;
    huart1.Init.Parity = UART_PARITY_NONE;
    huart1.Init.Mode = UART_MODE_TX_RX;
    huart1.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart1.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&huart1) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }

    /* RX DMA：Stream2 Channel4，循环。 */
    hdma_usart1_rx.Instance = DMA2_Stream2;
    hdma_usart1_rx.Init.Channel = DMA_CHANNEL_4;
    hdma_usart1_rx.Init.Direction = DMA_PERIPH_TO_MEMORY;
    hdma_usart1_rx.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma_usart1_rx.Init.MemInc = DMA_MINC_ENABLE;
    hdma_usart1_rx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    hdma_usart1_rx.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
    hdma_usart1_rx.Init.Mode = DMA_CIRCULAR;
    hdma_usart1_rx.Init.Priority = DMA_PRIORITY_HIGH;
    hdma_usart1_rx.Init.FIFOMode = DMA_FIFOMODE_DISABLE;
    if (HAL_DMA_Init(&hdma_usart1_rx) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
    __HAL_LINKDMA(&huart1, hdmarx, hdma_usart1_rx);

    /* TX DMA：Stream7 Channel4，单次。 */
    hdma_usart1_tx.Instance = DMA2_Stream7;
    hdma_usart1_tx.Init.Channel = DMA_CHANNEL_4;
    hdma_usart1_tx.Init.Direction = DMA_MEMORY_TO_PERIPH;
    hdma_usart1_tx.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma_usart1_tx.Init.MemInc = DMA_MINC_ENABLE;
    hdma_usart1_tx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    hdma_usart1_tx.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
    hdma_usart1_tx.Init.Mode = DMA_NORMAL;
    hdma_usart1_tx.Init.Priority = DMA_PRIORITY_MEDIUM;
    hdma_usart1_tx.Init.FIFOMode = DMA_FIFOMODE_DISABLE;
    if (HAL_DMA_Init(&hdma_usart1_tx) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
    __HAL_LINKDMA(&huart1, hdmatx, hdma_usart1_tx);

    HAL_NVIC_SetPriority(DMA2_Stream2_IRQn, 6U, 0U);
    HAL_NVIC_EnableIRQ(DMA2_Stream2_IRQn);
    HAL_NVIC_SetPriority(DMA2_Stream7_IRQn, 6U, 0U);
    HAL_NVIC_EnableIRQ(DMA2_Stream7_IRQn);
    HAL_NVIC_SetPriority(USART1_IRQn, 6U, 0U);
    HAL_NVIC_EnableIRQ(USART1_IRQn);

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    s_tx_busy = 0U;
    s_tx_abort_req = 0U;
    s_tx_skip_streak = 0U;
    s_rx_restart_pending = 0U;
    rx_account_reset();
    uart_wake_latency_init(&s_wake_latency);
    if (HAL_UART_Receive_DMA(&huart1, s_rx_buf, UART1_RX_BUF_SIZE) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
    __HAL_UART_ENABLE_IT(&huart1, UART_IT_IDLE);
}

/*
 * 非阻塞发送一帧心跳（仅 Input 任务调用）。
 *   返回 ACCEPTED：已拷入静态缓冲并启动 TX-DMA；g_hb_tx_accepted/g_loop_tx_count 各 +1。
 *   返回 SKIPPED_BUSY：上一帧在途，本帧丢弃，不覆盖缓冲；g_hb_tx_skipped +1。
 *   返回 FAILED：参数非法、HAL 状态不允许或启动失败；g_hb_tx_failed +1。
 */
bsp_uart1_tx_result_t bsp_uart1_send_heartbeat(const uint8_t *data, uint32_t len)
{
    bsp_uart1_tx_result_t result;
    uint8_t request_abort = 0U;

    if ((data == NULL) || (len == 0U) || (len > UART1_TX_BUF_SIZE))
    {
        taskENTER_CRITICAL();
        g_hb_tx_failed++;
        taskEXIT_CRITICAL();
        return BSP_UART1_TX_FAILED;
    }

    taskENTER_CRITICAL();

    if (s_tx_busy != 0U)
    {
        g_hb_tx_skipped++;
        if (s_tx_skip_streak < 0xFFFFFFFFU)
        {
            s_tx_skip_streak++;
        }
        if ((s_tx_skip_streak >= UART1_TX_ABORT_SKIP_STREAK) && (s_tx_abort_req == 0U))
        {
            s_tx_abort_req = 1U;
            g_uart_tx_abort_count++;
            request_abort = 1U;
        }
        taskEXIT_CRITICAL();

        if (request_abort != 0U)
        {
            /* 非阻塞：DMA 中止完成由 DMA2 Stream7 中断触发 UART_DMATxOnlyAbortCallback
             * -> HAL_UART_AbortTransmitCpltCallback；若 DMA 已不忙 HAL 会同步回调。
             * 仍放在临界区内，保证同步回调对 g_hb_tx_failed 的读-改-写不被错误 ISR 打断。 */
            taskENTER_CRITICAL();
            (void)HAL_UART_AbortTransmit_IT(&huart1);
            taskEXIT_CRITICAL();
        }
        return BSP_UART1_TX_SKIPPED_BUSY;
    }

    /* 空闲：拷入、占缓冲、启动 DMA、记接受计数在同一临界区内完成。
     * 临界区屏蔽了优先级 6 的 USART1/DMA2 中断，TC 回调不可能看到半提交状态；
     * 临界区内 HAL_UART_Transmit_DMA 只是配置并启动 DMA，没有等待/阻塞。 */
    (void)memcpy(s_tx_buf, data, (size_t)len);
    s_tx_busy = 1U;
    s_tx_skip_streak = 0U;
    s_tx_abort_req = 0U;
    if (HAL_UART_Transmit_DMA(&huart1, s_tx_buf, (uint16_t)len) == HAL_OK)
    {
        g_hb_tx_accepted++;
        g_loop_tx_count++;
        result = BSP_UART1_TX_ACCEPTED;
    }
    else
    {
        s_tx_busy = 0U;
        g_hb_tx_failed++;
        result = BSP_UART1_TX_FAILED;
    }

    taskEXIT_CRITICAL();
    return result;
}

/*
 * 任务上下文调用（Uart 任务循环开头）：把 RX 恢复从 ISR 延迟到任务上下文。
 * 任何 UART/DMA 错误都会让 HAL 停止 RX（RxState=READY）。只有 RxState=READY 且 RX DMA
 * 流已 READY 时才可直接 HAL_UART_Receive_DMA 重装；若 HAL 已把 RxState 置 READY 但 RX
 * 流仍在跑（例如 TX DMA 错误走 UART_DMAError 的公共收尾），先非阻塞中止 RX 流，由
 * HAL_UART_AbortReceiveCpltCallback 再把待恢复标志置回。全程在临界区内，避免与
 * Input 任务正在启动的 TX 共用 huart 锁/状态。
 */
void bsp_uart1_service(void)
{
    taskENTER_CRITICAL();

    if (s_rx_restart_pending != 0U)
    {
        s_rx_restart_pending = 0U;

        if (huart1.RxState == HAL_UART_STATE_READY)
        {
            if (huart1.hdmarx->State == HAL_DMA_STATE_BUSY)
            {
                (void)HAL_UART_AbortReceive_IT(&huart1);
            }
            else if (huart1.hdmarx->State == HAL_DMA_STATE_READY)
            {
                rx_account_reset();
                if (HAL_UART_Receive_DMA(&huart1, s_rx_buf, UART1_RX_BUF_SIZE) == HAL_OK)
                {
                    g_uart_rx_recovery_count++;
                    __HAL_UART_CLEAR_IDLEFLAG(&huart1);
                    __HAL_UART_ENABLE_IT(&huart1, UART_IT_IDLE);
                }
                else
                {
                    s_rx_restart_pending = 1U; /* 下轮再试 */
                }
            }
            else
            {
                s_rx_restart_pending = 1U; /* 流处于 TIMEOUT/ABORT/ERROR 等状态：下轮再看 */
            }
        }
        else if (huart1.RxState != HAL_UART_STATE_BUSY_RX)
        {
            s_rx_restart_pending = 1U; /* 中间态：下轮再试 */
        }
    }

    taskEXIT_CRITICAL();
}

/*
 * 仅 Uart 任务在 xTaskNotifyWait 返回 pdTRUE 后调用（任务上下文）。
 * 消费 ISR 记录的 RX/TX 唤醒事件并更新最大时延/计数；notify_value 为 xTaskNotifyWait
 * 返回的通知值（每次 vTaskNotifyGiveFromISR 加 1），>1 的差额计入通知合并数。
 * 全程临界区：优先级 6 的 USART1/DMA2 ISR 不能插入队列消费。
 */
void bsp_uart1_consume_wake_events(uint32_t notify_value)
{
    uint32_t now_tick;
    uint32_t now_cycle;
    uint32_t rx = 0U;
    uint32_t tx = 0U;

    /*
     * 时间戳必须在同一临界区内读取：若先读 now 再进临界区，优先级 6 的 USART1/DMA
     * 中断可能插入并记录更晚的事件，随后无符号差会下溢成极大的假时延。
     */
    taskENTER_CRITICAL();
    now_tick = (uint32_t)xTaskGetTickCount();
    now_cycle = (uint32_t)DWT->CYCCNT;
    (void)uart_wake_latency_consume(&s_wake_latency, now_cycle, now_tick, &rx, &tx);
    g_uart_wake_event_rx_count += rx;
    g_uart_wake_event_tx_count += tx;
    g_uart_wake_latency_max = s_wake_latency.max_cycles;
    g_uart_wake_latency_max_rx = s_wake_latency.max_rx_cycles;
    g_uart_wake_latency_max_tx = s_wake_latency.max_tx_cycles;
    g_uart_wake_latency_max_ticks = s_wake_latency.max_ticks;
    {
        uint32_t i;
        for (i = 0U; i < UART_WAKE_LATENCY_SAMPLES; i++)
        {
            g_uart_wake_lat_rx_last[i] = s_wake_latency.last_rx_cycles[i];
            g_uart_wake_lat_tx_last[i] = s_wake_latency.last_tx_cycles[i];
        }
        g_uart_wake_lat_rx_pos = (uint32_t)s_wake_latency.last_rx_pos;
        g_uart_wake_lat_tx_pos = (uint32_t)s_wake_latency.last_tx_pos;
    }
    g_uart_notify_dropped_count = s_wake_latency.dropped;
    if (notify_value > 1U)
    {
        g_uart_notify_merged_count += (notify_value - 1U);
    }
    taskEXIT_CRITICAL();
}

/* 轮询写一个字节（兼容外部短接自环调试用）。 */
void bsp_uart1_tx_byte(uint8_t b)
{
    uint32_t guard = 1000000U;
    while (((USART1->SR & USART_SR_TXE) == 0U) && (--guard != 0U))
    {
    }
    USART1->DR = (uint16_t)b;
}

#if defined(M2_TTS) || defined(M2_FINGER) || defined(M2_ESP)
/*
 * 读取 USART1 RX 循环 DMA 已收到的新增字节（仅 M2_TTS / M2_FINGER / M2_ESP 验证构建编译）。
 * 用独立读指针 s_drain_pos，按 DMA 当前写位置（NDTR）计算可读区间，不改动 uart_rx_account
 * 的分段记账。低速人工输入下不会落后超过一圈；若整圈被覆盖则以当前写位置为准。
 * 默认构建不定义这些宏，本段整体不编译，默认镜像与基线逐字节一致。
 */
static uint16_t s_drain_pos;

uint32_t bsp_uart1_read_rx(uint8_t *dst, uint32_t cap)
{
    uint16_t wr;
    uint32_t n = 0U;

    if ((dst == NULL) || (cap == 0U))
    {
        return 0U;
    }
    wr = (uint16_t)(UART1_RX_BUF_SIZE - __HAL_DMA_GET_COUNTER(&hdma_usart1_rx));
    while ((s_drain_pos != wr) && (n < cap))
    {
        dst[n] = s_rx_buf[s_drain_pos];
        n++;
        s_drain_pos = (uint16_t)((s_drain_pos + 1U) % UART1_RX_BUF_SIZE);
    }
    return n;
}
#endif

#if defined(M2_ESP) || defined(LOCK_INTEG)
#include "bsp_usart3.h"
#endif

/* RX IDLE 中断：由分段记账器计算自上次边界以来的新增字节并通知任务。 */
void USART1_IRQHandler(void)
{
    if (__HAL_UART_GET_FLAG(&huart1, UART_FLAG_IDLE) != RESET)
    {
        uint16_t pos;
        BaseType_t woken;

        /*
         * 先把已挂起的循环 DMA 半传输/全传输事件按时间顺序结算，再读取 NDTR 作为 IDLE 位置。
         * 若 IDLE 先推进 last_pos，随后到达的 HALF/FULL 会被误判迟到或被重复记为整圈。
         * DMA2_Stream2 与 USART1 同为优先级 6，不会互相抢占；这里手动补处理挂起标志，
         * 随后 DMA2_Stream2_IRQHandler 看到标志已清空即返回。
         */
        if ((DMA2->LISR & (DMA_LISR_HTIF2 | DMA_LISR_TCIF2)) != 0U)
        {
            HAL_DMA_IRQHandler(&hdma_usart1_rx);
        }

        __HAL_UART_CLEAR_IDLEFLAG(&huart1);

        pos = (uint16_t)(UART1_RX_BUF_SIZE - __HAL_DMA_GET_COUNTER(&hdma_usart1_rx));
        woken = rx_account_event(UART_RX_SEG_IDLE, pos);
        portYIELD_FROM_ISR(woken);
    }

    /* TC/TXE/错误交 HAL 处理：错误走 HAL_UART_ErrorCallback，TX 完成走 HAL_UART_TxCpltCallback。 */
    HAL_UART_IRQHandler(&huart1);
}

/* RX 循环 DMA 半传输回调（DMA2 Stream2 中断上下文）：位置固定为 buf_size/2。 */
void HAL_UART_RxHalfCpltCallback(UART_HandleTypeDef *huart)
{
    BaseType_t woken;

#if defined(M2_ESP) || defined(LOCK_INTEG)
    if ((huart != NULL) && (huart->Instance == USART3))
    {
        bsp_usart3_on_rx_half(huart);
        return;
    }
#endif
    if ((huart == NULL) || (huart->Instance != USART1))
    {
        return;
    }
    woken = rx_account_event(UART_RX_SEG_HALF, (uint16_t)(UART1_RX_BUF_SIZE / 2U));
    portYIELD_FROM_ISR(woken);
}

/* RX 循环 DMA 全传输回调（DMA2 Stream2 中断上下文）：位置回到 0，表示一圈边界。 */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
    BaseType_t woken;

#if defined(M2_ESP) || defined(LOCK_INTEG)
    if ((huart != NULL) && (huart->Instance == USART3))
    {
        bsp_usart3_on_rx_cplt(huart);
        return;
    }
#endif
    if ((huart == NULL) || (huart->Instance != USART1))
    {
        return;
    }
    woken = rx_account_event(UART_RX_SEG_FULL, 0U);
    portYIELD_FROM_ISR(woken);
}

/* USART1 TC 中断上下文（HAL_UART_IRQHandler -> UART_EndTransmit_IT）：仅此处算一帧完成。 */
void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    BaseType_t woken;

#if defined(M2_ESP) || defined(LOCK_INTEG)
    if ((huart != NULL) && (huart->Instance == USART3))
    {
        bsp_usart3_on_tx_cplt(huart);
        return;
    }
#endif
    if ((huart == NULL) || (huart->Instance != USART1))
    {
        return;
    }
    if (s_tx_busy == 0U)
    {
        return; /* 已按错误/中止结清的帧，迟到的 TC 不重复计完成 */
    }

    s_tx_busy = 0U;
    s_tx_abort_req = 0U;
    g_uart_isr_tx_count++;
    g_uart_isr_count++;
    g_hb_tx_done++;
    woken = notify_task_from_isr(UART_WAKE_SOURCE_TX);
    portYIELD_FROM_ISR(woken);
}

/* 非阻塞 TX 中止完成（DMA 中断上下文，或 HAL 无法中止时由任务同步调用）。 */
void HAL_UART_AbortTransmitCpltCallback(UART_HandleTypeDef *huart)
{
#if defined(M2_ESP) || defined(LOCK_INTEG)
    if ((huart != NULL) && (huart->Instance == USART3))
    {
        bsp_usart3_on_abort_tx(huart);
        return;
    }
#endif
    if ((huart == NULL) || (huart->Instance != USART1))
    {
        return;
    }
    if (s_tx_abort_req != 0U)
    {
        s_tx_abort_req = 0U;
        if (s_tx_busy != 0U)
        {
            s_tx_busy = 0U;
            g_hb_tx_failed++; /* 被中止的在途帧未完成：计失败，不计 done */
        }
    }
}

/* RX 中止完成（DMA 中断上下文）：仅置标志，真正的 HAL_UART_Receive_DMA 在任务里做。 */
void HAL_UART_AbortReceiveCpltCallback(UART_HandleTypeDef *huart)
{
#if defined(M2_ESP) || defined(LOCK_INTEG)
    if ((huart != NULL) && (huart->Instance == USART3))
    {
        bsp_usart3_on_abort_rx(huart);
        return;
    }
#endif
    if ((huart != NULL) && (huart->Instance == USART1))
    {
        s_rx_restart_pending = 1U;
    }
}

/*
 * UART 错误回调（USART1 或 DMA2 Stream2/7 中断上下文）。
 * 只计数、置 RX 恢复标志、对在途 TX 帧按 DMA 错误结清；不调用任何阻塞 HAL API。
 *   - PE/NE/FE/ORE 与 RX DMA 流错误计入 g_uart_rx_error_count；
 *   - 在途 TX DMA 流错误计入 g_uart_tx_error_count 与 g_hb_tx_failed，并释放缓冲；
 *   - 任何错误都置 s_rx_restart_pending（HAL 的错误处理会让 RX 停收）。
 * 注意：HAL 的 UART_DMAError 会同时调用 UART_EndRxTransfer/UART_EndTxTransfer；
 * 若 RX DMA 流出错时正好有一帧 TX 在途，HAL 会清掉 TX 中断但 TX 流仍在发送，随后
 * TC 回调仍可把该帧计入 done（s_tx_busy 未被清，因为 hdmatx->ErrorCode 无错）。
 */
void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    uint32_t err;
    uint32_t dma_err;
    uint32_t rx_err;
    uint32_t tx_dma_err;

#if defined(M2_ESP) || defined(LOCK_INTEG)
    if ((huart != NULL) && (huart->Instance == USART3))
    {
        bsp_usart3_on_error(huart);
        return;
    }
#endif
    if ((huart == NULL) || (huart->Instance != USART1))
    {
        return;
    }

    err = huart->ErrorCode;
    g_uart_error_count++;

    dma_err = ((err & HAL_UART_ERROR_DMA) != 0U) ? 1U : 0U;
    rx_err = (((err & (HAL_UART_ERROR_PE | HAL_UART_ERROR_NE |
                       HAL_UART_ERROR_FE | HAL_UART_ERROR_ORE)) != 0U) ||
              ((dma_err != 0U) && (huart->hdmarx != NULL) &&
               (huart->hdmarx->ErrorCode != HAL_DMA_ERROR_NONE))) ? 1U : 0U;
    tx_dma_err = ((dma_err != 0U) && (huart->hdmatx != NULL) &&
                  (huart->hdmatx->ErrorCode != HAL_DMA_ERROR_NONE)) ? 1U : 0U;

    if (rx_err != 0U)
    {
        g_uart_rx_error_count++;
    }
    if ((tx_dma_err != 0U) && (s_tx_busy != 0U))
    {
        g_uart_tx_error_count++;
        s_tx_busy = 0U;
        s_tx_abort_req = 0U;
        g_hb_tx_failed++;
    }

    s_rx_restart_pending = 1U;
}

void DMA2_Stream2_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&hdma_usart1_rx);
}

void DMA2_Stream7_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&hdma_usart1_tx);
}
