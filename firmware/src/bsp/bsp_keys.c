/*
 * 板载四键：KEY0=PA0, KEY1=PE2, KEY2=PE3, KEY3=PE4；上拉、按下接地（低有效）。
 * 依据 docs/03 板载已核。去抖在 input_task 以 10ms 采样完成。
 */
#include "stm32f4xx_hal.h"
#include "h1_io.h"

volatile uint32_t g_key_press[4];

void bsp_keys_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOE_CLK_ENABLE();

    /* PA0 = KEY0 */
    gpio.Pin = GPIO_PIN_0;
    gpio.Mode = GPIO_MODE_INPUT;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOA, &gpio);

    /* PE2/PE3/PE4 = KEY1..3 */
    gpio.Pin = GPIO_PIN_2 | GPIO_PIN_3 | GPIO_PIN_4;
    HAL_GPIO_Init(GPIOE, &gpio);
}

/* 返回 4 位掩码：bit0..3 对应 KEY0..3，按下(低电平)=1。 */
uint32_t bsp_keys_read_raw(void)
{
    uint32_t m = 0U;

    if (HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_0) == GPIO_PIN_RESET) { m |= 1U; }
    if (HAL_GPIO_ReadPin(GPIOE, GPIO_PIN_2) == GPIO_PIN_RESET) { m |= 2U; }
    if (HAL_GPIO_ReadPin(GPIOE, GPIO_PIN_3) == GPIO_PIN_RESET) { m |= 4U; }
    if (HAL_GPIO_ReadPin(GPIOE, GPIO_PIN_4) == GPIO_PIN_RESET) { m |= 8U; }

    return m;
}
