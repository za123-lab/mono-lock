/*
 * 蜂鸣器：PF8 经 S8050 NPN 驱动，高电平有效（docs/03 板载已核）。
 */
#include "stm32f4xx_hal.h"
#include "h1_io.h"

volatile uint32_t g_beep_on_count;

void bsp_beep_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOF_CLK_ENABLE();

    /* 先置低（不响），再切输出。 */
    HAL_GPIO_WritePin(GPIOF, GPIO_PIN_8, GPIO_PIN_RESET);

    gpio.Pin = GPIO_PIN_8;
    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOF, &gpio);

    HAL_GPIO_WritePin(GPIOF, GPIO_PIN_8, GPIO_PIN_RESET);
}

void bsp_beep_set(int on)
{
    HAL_GPIO_WritePin(GPIOF, GPIO_PIN_8, on ? GPIO_PIN_SET : GPIO_PIN_RESET);
    if (on)
    {
        g_beep_on_count++;
    }
}
