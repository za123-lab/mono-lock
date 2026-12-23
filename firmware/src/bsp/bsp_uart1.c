/*
 * USART1（PA9=TX / PA10=RX，AF7，115200 8N1）。
 * 提供两条中断唤醒通道：
 *   1) RX 循环 DMA + IDLE 中断：收到数据帧后 vTaskNotifyGiveFromISR 唤醒 Uart 任务。
 *   2) TX DMA 完成中断（DMA2 Stream7 Ch4）：一次自发 DMA 发送完成时同样唤醒任务。
 * 方案2不依赖外部短接，用于确定性验证 FromISR 唤醒与无数据超时（docs/13 T18 允许“串口或 DMA 完成中断”）。
 * 依据 docs/03：USART1 RX=DMA2 Stream2 Ch4，TX=DMA2 Stream7 Ch4（RM0090）。
 */
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "h1_io.h"

#define UART1_RX_BUF_SIZE   64U

UART_HandleTypeDef huart1;
DMA_HandleTypeDef  hdma_usart1_rx;
DMA_HandleTypeDef  hdma_usart1_tx;

static uint8_t  s_rx_buf[UART1_RX_BUF_SIZE];
static volatile uint16_t s_last_pos;
static uint8_t  s_tx_buf[1];

volatile uint32_t g_uart_isr_count;
volatile uint32_t g_uart_bytes;
volatile uint32_t g_uart_wake_count;
volatile uint32_t g_uart_timeout_count;
volatile uint32_t g_uart_wake_latency_max;
volatile uint32_t g_uart_isr_tick;
volatile uint32_t g_loop_tx_count;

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

    s_last_pos = 0U;
    if (HAL_UART_Receive_DMA(&huart1, s_rx_buf, UART1_RX_BUF_SIZE) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
    __HAL_UART_ENABLE_IT(&huart1, UART_IT_IDLE);
}

/* 触发一次 1 字节 TX-DMA；完成时由 DMA 完成中断唤醒任务（不依赖外部短接）。 */
void bsp_uart1_start_txdma_wake(void)
{
    if (huart1.gState == HAL_UART_STATE_READY)
    {
        s_tx_buf[0] = 0x55U;
        if (HAL_UART_Transmit_DMA(&huart1, s_tx_buf, 1U) == HAL_OK)
        {
            g_loop_tx_count++;
        }
    }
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

    /* TC/TXE/错误交 HAL 处理：清除 TC 中断避免风暴，并触达 HAL_UART_TxCpltCallback 唤醒任务。 */
    HAL_UART_IRQHandler(&huart1);
}

/* TX DMA 传输完成回调（在 DMA 完成中断上下文）：计为 USART1 DMA 完成中断并唤醒任务。 */
void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    BaseType_t woken = pdFALSE;

    if (huart->Instance == USART1)
    {
        g_uart_isr_count++; /* 计作一次 USART1(DMA) 完成中断 */
        g_uart_isr_tick = (uint32_t)xTaskGetTickCountFromISR();
        if (g_uart_task_handle != NULL)
        {
            vTaskNotifyGiveFromISR(g_uart_task_handle, &woken);
        }
        portYIELD_FROM_ISR(woken);
    }
}

void DMA2_Stream2_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&hdma_usart1_rx);
}

void DMA2_Stream7_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&hdma_usart1_tx);
}
