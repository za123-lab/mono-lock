/*
 * M2 霍尔门磁 BSP 实现：PB7 输入 + 上拉，读取 DOUT 数字电平。
 * 引脚映射与注意事项见 bsp_hall.h（docs/03 §2、docs/19 §E）。
 */
#include "stm32f4xx_hal.h"
#include "bsp_hall.h"

#define HALL_DOUT_GPIO_PORT GPIOB
#define HALL_DOUT_GPIO_PIN  GPIO_PIN_7

void bsp_hall_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOB_CLK_ENABLE();

    gpio.Pin = HALL_DOUT_GPIO_PIN;
    gpio.Mode = GPIO_MODE_INPUT;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(HALL_DOUT_GPIO_PORT, &gpio);
}

uint8_t bsp_hall_read(void)
{
    return (HAL_GPIO_ReadPin(HALL_DOUT_GPIO_PORT, HALL_DOUT_GPIO_PIN) == GPIO_PIN_SET) ? 1U : 0U;
}
