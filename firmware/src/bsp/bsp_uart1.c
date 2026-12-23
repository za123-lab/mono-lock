/*
 * USART1（PA9=TX / PA10=RX，AF7，115200 8N1，docs/03 已核）。
 *
 * 两条中断路径：
 *   1) RX：循环 DMA（DMA2 Stream2 Ch4）+ IDLE。IDLE 且 DMA 有新字节时计数并通知 Uart 任务。
 *   2) 心跳 TX：Input 任务每 1000ms 交来一行 fw_heartbeat 文本；BSP 拷入 384 字节静态缓冲，
 *      用 HAL_UART_Transmit_DMA（DMA2 Stream7 Ch4，单次）非阻塞发送。DMA 传输完成中断只清 DMAT
 *      并使能 USART TC 中断；真正完成在 USART1 TC 中断：
 *      USART1_IRQHandler -> HAL_UART_IRQHandler -> HAL_UART_TxCpltCallback。
 *      只有到达该回调才释放缓冲（s_tx_busy=0）、计 g_hb_tx_done，并通知 Uart 任务。
 *      （旧注释“TX DMA 完成中断唤醒任务”不准确：HAL 的 normal 模式 DMA 完成不直接调
 *       TxCpltCallback，唤醒来自随后的 USART1 TC 中断。）
 *   Uart 任务保留 300ms 限时等待：有通知记唤醒次数/最大时延，无通知记超时（超时对照）。
 *
 * 并发约定见 rtos_stats.h：
 *   - s_tx_busy 标记一帧已占用 s_tx_buf（从启动 DMA 到 TC 完成、错误或中止结束）。
 *   - 任务侧 send/service 用 taskENTER_CRITICAL()/taskEXIT_CRITICAL() 包住状态与计数操作；
 *     USART1/DMA2 的 ISR 优先级为 6（>= configMAX_SYSCALL_INTERRUPT_PRIORITY 0x50），
 *     被 BASEPRI 屏蔽，因此不会看到半提交的“状态 + HAL 启动 + 接受计数”。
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

#define UART1_RX_BUF_SIZE            64U
#define UART1_TX_BUF_SIZE            384U   /* = FW_HEARTBEAT_LINE_MAX；最长心跳 351 字节 */
#define UART1_TX_ABORT_SKIP_STREAK   3U     /* 连续 3 次忙碌跳过（约 3s）后请求中止 */

UART_HandleTypeDef huart1;
DMA_HandleTypeDef  hdma_usart1_rx;
DMA_HandleTypeDef  hdma_usart1_tx;

static uint8_t  s_rx_buf[UART1_RX_BUF_SIZE];
static volatile uint16_t s_last_pos;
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

extern TaskHandle_t g_uart_task_handle;
extern void vAssertCalled(const char *pcFile, unsigned long ulLine);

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

    s_tx_busy = 0U;
    s_tx_abort_req = 0U;
    s_tx_skip_streak = 0U;
    s_rx_restart_pending = 0U;
    s_last_pos = 0U;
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
                s_last_pos = 0U;
                if (HAL_UART_Receive_DMA(&huart1, s_rx_buf, UART1_RX_BUF_SIZE) == HAL_OK)
                {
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

/* 轮询写一个字节（兼容外部短接自环调试用）。 */
void bsp_uart1_tx_byte(uint8_t b)
{
    uint32_t guard = 1000000U;
    while (((USART1->SR & USART_SR_TXE) == 0U) && (--guard != 0U))
    {
    }
    USART1->DR = (uint16_t)b;
}

/* RX IDLE 中断：计算 DMA 环形缓冲新增字节并通知任务（外部短接时用）。 */
void USART1_IRQHandler(void)
{
    if (__HAL_UART_GET_FLAG(&huart1, UART_FLAG_IDLE) != RESET)
    {
        uint16_t pos;
        uint16_t n;
        BaseType_t woken = pdFALSE;

        __HAL_UART_CLEAR_IDLEFLAG(&huart1);

        pos = (uint16_t)(UART1_RX_BUF_SIZE - __HAL_DMA_GET_COUNTER(&hdma_usart1_rx));
        if (pos >= s_last_pos)
        {
            n = (uint16_t)(pos - s_last_pos);
        }
        else
        {
            n = (uint16_t)(UART1_RX_BUF_SIZE - s_last_pos + pos);
        }
        s_last_pos = pos;

        if (n > 0U)
        {
            g_uart_isr_rx_count++;
            g_uart_isr_count++;
            g_uart_bytes += n;
            g_uart_isr_tick = (uint32_t)xTaskGetTickCountFromISR();
            if (g_uart_task_handle != NULL)
            {
                vTaskNotifyGiveFromISR(g_uart_task_handle, &woken);
            }
            portYIELD_FROM_ISR(woken);
        }
    }

    /* TC/TXE/错误交 HAL 处理：错误走 HAL_UART_ErrorCallback，TX 完成走 HAL_UART_TxCpltCallback。 */
    HAL_UART_IRQHandler(&huart1);
}

/* USART1 TC 中断上下文（HAL_UART_IRQHandler -> UART_EndTransmit_IT）：仅此处算一帧完成。 */
void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    BaseType_t woken = pdFALSE;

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
    g_uart_isr_tick = (uint32_t)xTaskGetTickCountFromISR();
    if (g_uart_task_handle != NULL)
    {
        vTaskNotifyGiveFromISR(g_uart_task_handle, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

/* 非阻塞 TX 中止完成（DMA 中断上下文，或 HAL 无法中止时由任务同步调用）。 */
void HAL_UART_AbortTransmitCpltCallback(UART_HandleTypeDef *huart)
{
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
