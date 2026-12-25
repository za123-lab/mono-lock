/*
 * M2 RGB 三色 BSP 实现：PF11/PB1/PB0 推挽输出。
 * 引脚映射与安全边界见 bsp_rgb.h（docs/03 §2、docs/19 §F）。
 *
 * 极性：本板实测为“共阴、高电平点亮”（active-high）。依据 2026-12-25 上板实测：
 *   按共阳(active-low)驱动时，灯板显示序列恰为逻辑颜色的按位取反
 *   （红→青、绿→紫、蓝→黄、黄→蓝、青→红、紫→绿、白→灭、灭→白），
 *   说明三路 LED 为高电平点亮，故 RGB_ACTIVE_LOW=0。
 */
#include "stm32f4xx_hal.h"
#include "bsp_rgb.h"

#define RGB_R_PORT GPIOF
#define RGB_R_PIN  GPIO_PIN_11
#define RGB_G_PORT GPIOB
#define RGB_G_PIN  GPIO_PIN_1
#define RGB_B_PORT GPIOB
#define RGB_B_PIN  GPIO_PIN_0

/* 0=共阴/高电平点亮（本板实测）；1=共阳/低电平点亮。 */
#define RGB_ACTIVE_LOW 0

static void rgb_write(GPIO_TypeDef *port, uint16_t pin, int on)
{
#if RGB_ACTIVE_LOW
    HAL_GPIO_WritePin(port, pin, on ? GPIO_PIN_RESET : GPIO_PIN_SET);
#else
    HAL_GPIO_WritePin(port, pin, on ? GPIO_PIN_SET : GPIO_PIN_RESET);
#endif
}

void bsp_rgb_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOF_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();

    /* 预置为“灭”电平再切输出，避免上电毛刺点亮（STM32F4 无 BRR，用 BSRR 高 16 位复位）。 */
#if RGB_ACTIVE_LOW
    GPIOF->BSRR = (uint32_t)RGB_R_PIN;
    GPIOB->BSRR = (uint32_t)(RGB_G_PIN | RGB_B_PIN);
#else
    GPIOF->BSRR = ((uint32_t)RGB_R_PIN << 16);
    GPIOB->BSRR = ((uint32_t)(RGB_G_PIN | RGB_B_PIN) << 16);
#endif

    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;

    gpio.Pin = RGB_R_PIN;
    HAL_GPIO_Init(RGB_R_PORT, &gpio);
    gpio.Pin = (uint16_t)(RGB_G_PIN | RGB_B_PIN);
    HAL_GPIO_Init(GPIOB, &gpio);

    bsp_rgb_show_bits(0U);
}

void bsp_rgb_show_bits(uint8_t bits)
{
    rgb_write(RGB_R_PORT, RGB_R_PIN, ((bits & 0x01U) != 0U) ? 1 : 0);
    rgb_write(RGB_G_PORT, RGB_G_PIN, ((bits & 0x02U) != 0U) ? 1 : 0);
    rgb_write(RGB_B_PORT, RGB_B_PIN, ((bits & 0x04U) != 0U) ? 1 : 0);
}
