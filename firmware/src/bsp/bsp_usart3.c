#if defined(M2_ESP) || defined(LOCK_INTEG)
/*
 * ESP-01 / ESP8266 USART3 DMA BSP 实现。说明与引脚/资源依据见 bsp_usart3.h。
 * 整个文件受 M2_ESP 宏保护：默认构建为空翻译单元，不配置 PB10/PB11，不定义 huart3。
 */
#include <string.h>
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "bsp_usart3.h"
#include "uart_rx_account.h"
#include "lock_deadline.h"

#define ESP_RX_RING_MASK    (BSP_USART3_RX_BUF_SIZE - 1u)

UART_HandleTypeDef huart3;
DMA_HandleTypeDef  hdma_usart3_rx;
DMA_HandleTypeDef  hdma_usart3_tx;

/* 常规 SRAM 中的 DMA 缓冲（绝不放入 64 KiB CCM，docs/11 §3）。 */
static uint8_t s_rx_buf[BSP_USART3_RX_BUF_SIZE];
static uint8_t s_tx_buf[BSP_USART3_TX_BUF_SIZE];

static uart_rx_account_t  s_rx_account;
static volatile uint32_t  s_rx_produced;       /* ISR 单调递增生产总字节数 */
static uint32_t           s_rx_consumed;       /* 任务侧单调递增消费总字节数 */
static volatile uint8_t   s_rx_restart_pending;
static volatile uint32_t  s_rx_gen;            /* RX 流代次：覆盖/线路错/重装/改速时递增(S04) */

static volatile uint8_t   s_tx_busy;
static volatile uint16_t  s_tx_active_len;
static volatile uint8_t   s_tx_cleanup_pending;/* TX 缓冲待任务上下文清理(S03) */
static volatile uint16_t  s_tx_cleanup_len;
static uint32_t           s_baud;
static TaskHandle_t       s_notify_task;

volatile uint32_t g_esp_rx_bytes;
volatile uint32_t g_esp_rx_overflow;
volatile uint32_t g_esp_rx_errors;
volatile uint32_t g_esp_rx_ore;
volatile uint32_t g_esp_rx_fe;
volatile uint32_t g_esp_rx_ne;
volatile uint32_t g_esp_rx_pe;
volatile uint32_t g_esp_rx_recovery;
volatile uint32_t g_esp_rx_idle_cnt;
volatile uint32_t g_esp_tx_bytes;
volatile uint32_t g_esp_tx_done;
volatile uint32_t g_esp_tx_errors;

extern void vAssertCalled(const char *pcFile, unsigned long ulLine);

static void rx_ring_reset_locked(void)
{
    if (uart_rx_account_init(&s_rx_account, (uint16_t)BSP_USART3_RX_BUF_SIZE) == 0)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
    s_rx_produced = 0u;
    s_rx_consumed = 0u;
    s_rx_gen++;
}

static BaseType_t rx_account_event_isr(uart_rx_seg_t seg, uint16_t pos)
{
    uart_rx_account_delta_t delta;
    BaseType_t woken = pdFALSE;

    if (seg == UART_RX_SEG_IDLE)
    {
        g_esp_rx_idle_cnt++;
    }

    delta = uart_rx_account_push(&s_rx_account, seg, pos);
    if ((delta.invalid != 0u) || (delta.stale != 0u) || (delta.bytes == 0u))
    {
        return pdFALSE;
    }

    s_rx_produced += delta.bytes;
    g_esp_rx_bytes += delta.bytes;

    if (s_notify_task != NULL)
    {
        vTaskNotifyGiveFromISR(s_notify_task, &woken);
    }
    return woken;
}

static void clear_tx_buf_isr(uint16_t len)
{
    uint16_t i;
    volatile uint8_t *p = s_tx_buf;
    if (len > BSP_USART3_TX_BUF_SIZE)
    {
        len = BSP_USART3_TX_BUF_SIZE;
    }
    for (i = 0u; i < len; i++)
    {
        p[i] = 0u;
    }
}

void bsp_usart3_init(uint32_t baud)
{
    GPIO_InitTypeDef gpio = {0};

    if (baud == 0u)
    {
        baud = BSP_USART3_DEFAULT_BAUD;
    }
    s_baud = baud;

    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_USART3_CLK_ENABLE();
    __HAL_RCC_DMA1_CLK_ENABLE();

    gpio.Pin = GPIO_PIN_10 | GPIO_PIN_11; /* PB10=USART3_TX, PB11=USART3_RX */
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF7_USART3;
    HAL_GPIO_Init(GPIOB, &gpio);

    huart3.Instance = USART3;
    huart3.Init.BaudRate = baud;
    huart3.Init.WordLength = UART_WORDLENGTH_8B;
    huart3.Init.StopBits = UART_STOPBITS_1;
    huart3.Init.Parity = UART_PARITY_NONE;
    huart3.Init.Mode = UART_MODE_TX_RX;
    huart3.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart3.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&huart3) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }

    /* RX DMA：DMA1 Stream1 Channel4，循环模式。 */
    hdma_usart3_rx.Instance = DMA1_Stream1;
    hdma_usart3_rx.Init.Channel = DMA_CHANNEL_4;
    hdma_usart3_rx.Init.Direction = DMA_PERIPH_TO_MEMORY;
    hdma_usart3_rx.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma_usart3_rx.Init.MemInc = DMA_MINC_ENABLE;
    hdma_usart3_rx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    hdma_usart3_rx.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
    hdma_usart3_rx.Init.Mode = DMA_CIRCULAR;
    hdma_usart3_rx.Init.Priority = DMA_PRIORITY_HIGH;
    hdma_usart3_rx.Init.FIFOMode = DMA_FIFOMODE_DISABLE;
    if (HAL_DMA_Init(&hdma_usart3_rx) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
    __HAL_LINKDMA(&huart3, hdmarx, hdma_usart3_rx);

    /* TX DMA：DMA1 Stream3 Channel4，单次模式。 */
    hdma_usart3_tx.Instance = DMA1_Stream3;
    hdma_usart3_tx.Init.Channel = DMA_CHANNEL_4;
    hdma_usart3_tx.Init.Direction = DMA_MEMORY_TO_PERIPH;
    hdma_usart3_tx.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma_usart3_tx.Init.MemInc = DMA_MINC_ENABLE;
    hdma_usart3_tx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    hdma_usart3_tx.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
    hdma_usart3_tx.Init.Mode = DMA_NORMAL;
    hdma_usart3_tx.Init.Priority = DMA_PRIORITY_MEDIUM;
    hdma_usart3_tx.Init.FIFOMode = DMA_FIFOMODE_DISABLE;
    if (HAL_DMA_Init(&hdma_usart3_tx) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
    __HAL_LINKDMA(&huart3, hdmatx, hdma_usart3_tx);

    HAL_NVIC_SetPriority(DMA1_Stream1_IRQn, 6u, 0u);
    HAL_NVIC_EnableIRQ(DMA1_Stream1_IRQn);
    HAL_NVIC_SetPriority(DMA1_Stream3_IRQn, 6u, 0u);
    HAL_NVIC_EnableIRQ(DMA1_Stream3_IRQn);
    HAL_NVIC_SetPriority(USART3_IRQn, 6u, 0u);
    HAL_NVIC_EnableIRQ(USART3_IRQn);

    s_tx_busy = 0u;
    s_tx_active_len = 0u;
    s_rx_restart_pending = 0u;
    rx_ring_reset_locked();

    /* 清残留硬件状态标志后再启动循环 DMA 与 IDLE 中断。 */
    {
        volatile uint32_t tmp = USART3->SR;
        (void)tmp;
        tmp = USART3->DR;
        (void)tmp;
    }
    if (HAL_UART_Receive_DMA(&huart3, s_rx_buf, (uint16_t)BSP_USART3_RX_BUF_SIZE) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
    __HAL_UART_CLEAR_IDLEFLAG(&huart3);
    __HAL_UART_ENABLE_IT(&huart3, UART_IT_IDLE);
}

int bsp_usart3_set_baud(uint32_t baud)
{
    if ((baud < 1200u) || (baud > 2000000u))
    {
        return -1;
    }
    /* S01：拒绝在途事务；短临界区只切状态，绝不在临界区内调用依赖 HAL_GetTick 的同步 Abort */
    taskENTER_CRITICAL();
    if (s_tx_busy != 0u)
    {
        taskEXIT_CRITICAL();
        return -2;
    }
    __HAL_UART_DISABLE_IT(&huart3, UART_IT_IDLE);
    s_rx_restart_pending = 0u;
    taskEXIT_CRITICAL();

    /* 任务态分步停止收发（此时 TIM6/SysTick 时基正常，Abort 的超时逻辑有效） */
    if (HAL_UART_Abort(&huart3) != HAL_OK)
    {
        __HAL_UART_CLEAR_IDLEFLAG(&huart3);
        __HAL_UART_ENABLE_IT(&huart3, UART_IT_IDLE);
        return -1;
    }
    s_tx_busy = 0u;
    s_tx_active_len = 0u;

    huart3.Init.BaudRate = baud;
    if (HAL_UART_Init(&huart3) != HAL_OK)
    {
        /* 失败回退旧速率并尽力恢复接收，绝不报告成功 */
        huart3.Init.BaudRate = s_baud;
        (void)HAL_UART_Init(&huart3);
        (void)HAL_UART_Receive_DMA(&huart3, s_rx_buf, (uint16_t)BSP_USART3_RX_BUF_SIZE);
        __HAL_UART_CLEAR_IDLEFLAG(&huart3);
        __HAL_UART_ENABLE_IT(&huart3, UART_IT_IDLE);
        return -1;
    }
    s_baud = baud;
    rx_ring_reset_locked();
    if (HAL_UART_Receive_DMA(&huart3, s_rx_buf, (uint16_t)BSP_USART3_RX_BUF_SIZE) != HAL_OK)
    {
        return -1;
    }
    __HAL_UART_CLEAR_IDLEFLAG(&huart3);
    __HAL_UART_ENABLE_IT(&huart3, UART_IT_IDLE);
    return 0;
}

void bsp_usart3_set_notify_task(TaskHandle_t task_handle)
{
    taskENTER_CRITICAL();
    s_notify_task = task_handle;
    taskEXIT_CRITICAL();
}

void bsp_usart3_service(void)
{
    taskENTER_CRITICAL();
    /* S03：任务上下文擦除上一帧 TX 残留（ISR 仅置标志），擦完才真正发布空闲 */
    if ((s_tx_cleanup_pending != 0u) && (s_tx_busy == 0u))
    {
        clear_tx_buf_isr(s_tx_cleanup_len);
        s_tx_cleanup_pending = 0u;
        s_tx_cleanup_len = 0u;
    }
    if (s_rx_restart_pending != 0u)
    {
        s_rx_restart_pending = 0u;

        if (huart3.RxState == HAL_UART_STATE_READY)
        {
            if (huart3.hdmarx->State == HAL_DMA_STATE_BUSY)
            {
                (void)HAL_UART_AbortReceive_IT(&huart3);
            }
            else if (huart3.hdmarx->State == HAL_DMA_STATE_READY)
            {
                rx_ring_reset_locked();
                if (HAL_UART_Receive_DMA(&huart3, s_rx_buf, (uint16_t)BSP_USART3_RX_BUF_SIZE) == HAL_OK)
                {
                    g_esp_rx_recovery++;
                    __HAL_UART_CLEAR_IDLEFLAG(&huart3);
                    __HAL_UART_ENABLE_IT(&huart3, UART_IT_IDLE);
                }
                else
                {
                    s_rx_restart_pending = 1u;
                }
            }
            else
            {
                s_rx_restart_pending = 1u;
            }
        }
        else if (huart3.RxState != HAL_UART_STATE_BUSY_RX)
        {
            s_rx_restart_pending = 1u;
        }
    }
    taskEXIT_CRITICAL();
}

int bsp_usart3_tx_busy(void)
{
    return (s_tx_busy != 0u) ? 1 : 0;
}

int bsp_usart3_send(const uint8_t *data, uint32_t len, uint32_t wait_prev_ms)
{
    uint32_t deadline;

    if ((data == NULL) || (len == 0u) || (len > BSP_USART3_TX_BUF_SIZE))
    {
        g_esp_tx_errors++;
        return -1;
    }

    if ((s_tx_busy != 0u) && (wait_prev_ms > 0u))
    {
        deadline = (uint32_t)xTaskGetTickCount() + pdMS_TO_TICKS(wait_prev_ms);
        while (s_tx_busy != 0u)
        {
            if (lock_deadline_expired((uint32_t)xTaskGetTickCount(), deadline) != 0)
            {
                return -2;
            }
            vTaskDelay(1);
        }
    }

    taskENTER_CRITICAL();
    if (s_tx_busy != 0u)
    {
        taskEXIT_CRITICAL();
        return -2;
    }
    /* S03：在任务上下文擦除上一帧残留后再复用缓冲（ISR 不再做长清零） */
    if (s_tx_cleanup_pending != 0u)
    {
        clear_tx_buf_isr(s_tx_cleanup_len);
        s_tx_cleanup_pending = 0u;
        s_tx_cleanup_len = 0u;
    }

    (void)memcpy(s_tx_buf, data, (size_t)len);
    s_tx_busy = 1u;
    s_tx_active_len = (uint16_t)len;
    if (HAL_UART_Transmit_DMA(&huart3, s_tx_buf, (uint16_t)len) == HAL_OK)
    {
        g_esp_tx_bytes += len;
        taskEXIT_CRITICAL();
        return 0;
    }

    clear_tx_buf_isr((uint16_t)len);
    s_tx_busy = 0u;
    s_tx_active_len = 0u;
    g_esp_tx_errors++;
    taskEXIT_CRITICAL();
    return -1;
}

uint32_t bsp_usart3_read(uint8_t *dst, uint32_t cap)
{
    uint32_t produced;
    uint32_t avail;
    uint32_t take;
    uint32_t pos;
    uint32_t first;
    uint32_t after_prod;
    uint32_t gen0;
    uint32_t gen1;

    if ((dst == NULL) || (cap == 0u))
    {
        return 0u;
    }

    taskENTER_CRITICAL();
    gen0 = s_rx_gen;
    produced = s_rx_produced;
    avail = produced - s_rx_consumed;
    if (avail > BSP_USART3_RX_BUF_SIZE)
    {
        g_esp_rx_overflow += (avail - BSP_USART3_RX_BUF_SIZE);
        s_rx_consumed = produced - BSP_USART3_RX_BUF_SIZE;
        avail = BSP_USART3_RX_BUF_SIZE;
        s_rx_gen++;              /* 覆盖发生：代次递增 */
        gen0 = s_rx_gen;
    }
    take = (avail < cap) ? avail : cap;
    pos = s_rx_consumed & ESP_RX_RING_MASK;
    taskEXIT_CRITICAL();

    if (take == 0u)
    {
        return 0u;
    }

    first = BSP_USART3_RX_BUF_SIZE - pos;
    if (first >= take)
    {
        (void)memcpy(dst, &s_rx_buf[pos], (size_t)take);
    }
    else
    {
        (void)memcpy(dst, &s_rx_buf[pos], (size_t)first);
        (void)memcpy(&dst[first], &s_rx_buf[0], (size_t)(take - first));
    }

    taskENTER_CRITICAL();
    gen1 = s_rx_gen;
    after_prod = s_rx_produced;
    /* 拷贝期间若代次改变（覆盖/线路错/重装/改速），丢弃可疑块并返回 0 交由上层隔离(S04) */
    if (gen1 != gen0)
    {
        taskEXIT_CRITICAL();
        return 0u;
    }
    /* 检查拷贝期间 DMA 是否套圈覆写了刚读过的尾部区间。 */
    if ((after_prod - s_rx_consumed) > BSP_USART3_RX_BUF_SIZE)
    {
        uint32_t lost = (after_prod - s_rx_consumed) - BSP_USART3_RX_BUF_SIZE;
        g_esp_rx_overflow += lost;
        s_rx_consumed = after_prod - BSP_USART3_RX_BUF_SIZE;
        s_rx_gen++;
        taskEXIT_CRITICAL();
        return 0u;
    }
    s_rx_consumed += take;
    taskEXIT_CRITICAL();
    return take;
}

void bsp_usart3_flush_rx(void)
{
    taskENTER_CRITICAL();
    s_rx_consumed = s_rx_produced;
    taskEXIT_CRITICAL();
}

uint32_t bsp_usart3_get_baud(void)
{
    return s_baud;
}

uint32_t bsp_usart3_get_rx_gen(void)
{
    return s_rx_gen;
}

/* ---- 中断与 HAL 回调（均运行在优先级 6，串行不互相抢占） ---- */

void USART3_IRQHandler(void)
{
    if (__HAL_UART_GET_FLAG(&huart3, UART_FLAG_IDLE) != RESET)
    {
        uint16_t pos;
        BaseType_t woken;

        /* 先结算挂起的 DMA1 Stream1 HT/TC，避免 IDLE 抢先推进 last_pos 造成边界乱序。 */
        if ((DMA1->LISR & (DMA_LISR_HTIF1 | DMA_LISR_TCIF1)) != 0u)
        {
            HAL_DMA_IRQHandler(&hdma_usart3_rx);
        }

        __HAL_UART_CLEAR_IDLEFLAG(&huart3);

        pos = (uint16_t)(BSP_USART3_RX_BUF_SIZE - __HAL_DMA_GET_COUNTER(&hdma_usart3_rx));
        woken = rx_account_event_isr(UART_RX_SEG_IDLE, pos);
        portYIELD_FROM_ISR(woken);
    }

    HAL_UART_IRQHandler(&huart3);
}

void DMA1_Stream1_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&hdma_usart3_rx);
}

void DMA1_Stream3_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&hdma_usart3_tx);
}

void bsp_usart3_on_rx_half(UART_HandleTypeDef *huart)
{
    BaseType_t woken;
    (void)huart;
    woken = rx_account_event_isr(UART_RX_SEG_HALF, (uint16_t)(BSP_USART3_RX_BUF_SIZE / 2u));
    portYIELD_FROM_ISR(woken);
}

void bsp_usart3_on_rx_cplt(UART_HandleTypeDef *huart)
{
    BaseType_t woken;
    (void)huart;
    woken = rx_account_event_isr(UART_RX_SEG_FULL, 0u);
    portYIELD_FROM_ISR(woken);
}

void bsp_usart3_on_tx_cplt(UART_HandleTypeDef *huart)
{
    BaseType_t woken = pdFALSE;
    (void)huart;

    if (s_tx_busy == 0u)
    {
        return;
    }
    /* 不在 ISR 做长清零：记录待清理长度，任务上下文擦除后才算真正空闲(S03) */
    s_tx_cleanup_len = s_tx_active_len;
    s_tx_cleanup_pending = 1u;
    s_tx_active_len = 0u;
    s_tx_busy = 0u;
    g_esp_tx_done++;

    if (s_notify_task != NULL)
    {
        vTaskNotifyGiveFromISR(s_notify_task, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

void bsp_usart3_on_abort_tx(UART_HandleTypeDef *huart)
{
    (void)huart;
    if (s_tx_busy != 0u)
    {
        s_tx_cleanup_len = s_tx_active_len;
        s_tx_cleanup_pending = 1u;
        s_tx_active_len = 0u;
        s_tx_busy = 0u;
        g_esp_tx_errors++;
    }
}

void bsp_usart3_on_abort_rx(UART_HandleTypeDef *huart)
{
    (void)huart;
    s_rx_restart_pending = 1u;
}

void bsp_usart3_on_error(UART_HandleTypeDef *huart)
{
    uint32_t err = huart->ErrorCode;
    uint32_t dma_err = ((err & HAL_UART_ERROR_DMA) != 0u) ? 1u : 0u;

    g_esp_rx_errors++;
    if ((err & HAL_UART_ERROR_ORE) != 0u) { g_esp_rx_ore++; }
    if ((err & HAL_UART_ERROR_FE) != 0u)  { g_esp_rx_fe++; }
    if ((err & HAL_UART_ERROR_NE) != 0u)  { g_esp_rx_ne++; }
    if ((err & HAL_UART_ERROR_PE) != 0u)  { g_esp_rx_pe++; }

    if ((dma_err != 0u) && (huart->hdmatx != NULL) &&
        (huart->hdmatx->ErrorCode != HAL_DMA_ERROR_NONE) && (s_tx_busy != 0u))
    {
        s_tx_cleanup_len = s_tx_active_len;
        s_tx_cleanup_pending = 1u;
        s_tx_active_len = 0u;
        s_tx_busy = 0u;
        g_esp_tx_errors++;
    }

    s_rx_gen++;            /* 线路/DMA 错误：代次递增，丢弃可疑半包(S04) */
    s_rx_restart_pending = 1u;
}

#endif /* M2_ESP || LOCK_INTEG */
