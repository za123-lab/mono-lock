#if defined(M2_TTS) || defined(LOCK_INTEG)
/*
 * 中文 TTS 单向发送 BSP 实现：PC6 = USART6_TX，9600 8N1，仅 TX。
 * 引脚边界见 bsp_usart6_tx.h（docs/03 §2、docs/19 §D）。
 * 整个文件受 M2_TTS 宏保护：默认构建为空翻译单元，不配置 PC6、不定义 huart6。
 */
#include "stm32f4xx_hal.h"
#include "bsp_usart6_tx.h"

#define TTS_UART_PORT   GPIOC
#define TTS_UART_TX_PIN GPIO_PIN_6   /* PC6 = USART6_TX（P8-8），草案待核 */
#define TTS_UART_BAUD   9600U

UART_HandleTypeDef huart6;

void bsp_usart6_tx_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_USART6_CLK_ENABLE();

    gpio.Pin = TTS_UART_TX_PIN;
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF8_USART6;
    HAL_GPIO_Init(TTS_UART_PORT, &gpio);

    huart6.Instance = USART6;
    huart6.Init.BaudRate = TTS_UART_BAUD;
    huart6.Init.WordLength = UART_WORDLENGTH_8B;
    huart6.Init.StopBits = UART_STOPBITS_1;
    huart6.Init.Parity = UART_PARITY_NONE;
    huart6.Init.Mode = UART_MODE_TX; /* 只发不收 */
    huart6.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart6.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&huart6) != HAL_OK)
    {
        extern void vAssertCalled(const char *pcFile, unsigned long ulLine);
        vAssertCalled(__FILE__, __LINE__);
    }
}

int bsp_usart6_tx_send(const uint8_t *data, uint32_t len)
{
    uint32_t timeout_ms;

    if ((data == NULL) || (len == 0U) || (len > 0xFFFFU))
    {
        return -1;
    }
    /* 9600 8N1 ≈ 1.04 ms/字节；留 200 ms + 2× 余量，避免误超时。 */
    timeout_ms = 200U + (len * 2U);
    if (HAL_UART_Transmit(&huart6, (uint8_t *)data, (uint16_t)len, timeout_ms) != HAL_OK)
    {
        return -1;
    }
    return 0;
}
#endif /* M2_TTS */
