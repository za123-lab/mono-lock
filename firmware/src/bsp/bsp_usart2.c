#if defined(M2_FINGER) || defined(LOCK_INTEG)
/*
 * FPM10A 指纹模块 USART2 BSP 实现。说明与引脚依据见 bsp_usart2.h。
 * 整个文件受 M2_FINGER 宏保护：默认构建为空翻译单元，不配置 PA2/PA3、不定义 huart2。
 */
#include "stm32f4xx_hal.h"
#include "bsp_usart2.h"

#define FP_UART_BAUD        57600u
#define FP_RX_RING_SIZE     256u
#define FP_RX_RING_MASK     (FP_RX_RING_SIZE - 1u)

UART_HandleTypeDef huart2;

static volatile uint8_t  s_ring[FP_RX_RING_SIZE];
static volatile uint16_t s_head;
static volatile uint16_t s_tail;

volatile uint32_t g_fp_rx_bytes;
volatile uint32_t g_fp_rx_overflow;
volatile uint32_t g_fp_rx_errors;

void bsp_usart2_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_USART2_CLK_ENABLE();

    gpio.Pin = GPIO_PIN_2 | GPIO_PIN_3; /* PA2 TX / PA3 RX */
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOA, &gpio);

    huart2.Instance = USART2;
    huart2.Init.BaudRate = FP_UART_BAUD;
    huart2.Init.WordLength = UART_WORDLENGTH_8B;
    huart2.Init.StopBits = UART_STOPBITS_1;
    huart2.Init.Parity = UART_PARITY_NONE;
    huart2.Init.Mode = UART_MODE_TX_RX;
    huart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart2.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&huart2) != HAL_OK)
    {
        extern void vAssertCalled(const char *pcFile, unsigned long ulLine);
        vAssertCalled(__FILE__, __LINE__);
    }

    s_head = 0u;
    s_tail = 0u;
    /* 清残留线路错误标志（读 SR 再读 DR），随后使能 RXNE 中断。 */
    {
        volatile uint32_t tmp = USART2->SR;
        (void)tmp;
        tmp = USART2->DR;
        (void)tmp;
    }
    __HAL_UART_ENABLE_IT(&huart2, UART_IT_RXNE);

    HAL_NVIC_SetPriority(USART2_IRQn, 8u, 0u);
    HAL_NVIC_EnableIRQ(USART2_IRQn);
}

int bsp_usart2_send(const uint8_t *data, uint32_t len)
{
    uint32_t timeout_ms;

    if ((data == NULL) || (len == 0u) || (len > 0xFFFFu))
    {
        return -1;
    }
    /* 57600 8N1 ≈ 0.174 ms/字节；短帧轮询，留 100 ms + 2× 余量。 */
    timeout_ms = 100u + (len * 2u);
    if (HAL_UART_Transmit(&huart2, (uint8_t *)data, (uint16_t)len, timeout_ms) != HAL_OK)
    {
        return -1;
    }
    return 0;
}

uint32_t bsp_usart2_read(uint8_t *dst, uint32_t cap)
{
    uint32_t n = 0u;

    if ((dst == NULL) || (cap == 0u))
    {
        return 0u;
    }
    /* 单生产者（ISR 写 head）/单消费者（任务读 tail），16 位索引原子读写。 */
    while ((s_tail != s_head) && (n < cap))
    {
        dst[n] = s_ring[s_tail];
        n++;
        s_tail = (uint16_t)((s_tail + 1u) & FP_RX_RING_MASK);
    }
    return n;
}

void bsp_usart2_flush_rx(void)
{
    s_tail = s_head;
}

void USART2_IRQHandler(void)
{
    uint32_t sr = USART2->SR;

    if ((sr & USART_SR_RXNE) != 0u)
    {
        uint8_t b = (uint8_t)(USART2->DR & 0xFFu);
        uint16_t next = (uint16_t)((s_head + 1u) & FP_RX_RING_MASK);

        g_fp_rx_bytes++;
        if (next == s_tail)
        {
            g_fp_rx_overflow++;
        }
        else
        {
            s_ring[s_head] = b;
            s_head = next;
        }
    }
    if ((sr & (USART_SR_ORE | USART_SR_FE | USART_SR_NE | USART_SR_PE)) != 0u)
    {
        /* 读 SR 后再读 DR 清线路错误标志；丢弃错误字节，不交给解析器。 */
        volatile uint32_t tmp = USART2->DR;
        (void)tmp;
        g_fp_rx_errors++;
    }
}
#endif /* M2_FINGER */
