/*
 * 板载 LED（PF9 / PF10，低电平点亮）—— 使用 HAL GPIO 驱动。
 * 引脚依据 docs/03-引脚分配表.md（板载已核）。实板 D1/D2 均为红色。
 * 最小系统用双灯交替闪烁作为 FreeRTOS 任务切换的回归项。
 */
#include "stm32f4xx_hal.h"
#include "board_pins.h"
#include "rtos_app.h"

void board_leds_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOF_CLK_ENABLE();

    /* 低电平点亮：先预置 ODR 为高（灭），再切输出模式，避免上电瞬间毛刺点亮。 */
    GPIOF->BSRR = (uint16_t)((1U << PIN_LED0_PIN) | (1U << PIN_LED1_PIN));

    gpio.Pin = (uint16_t)((1U << PIN_LED0_PIN) | (1U << PIN_LED1_PIN));
    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOF, &gpio);

    board_leds_off();
}

void board_leds_off(void)
{
    /* 低电平点亮，故灭灯为置高。 */
    HAL_GPIO_WritePin(GPIOF, (uint16_t)(1U << PIN_LED0_PIN), GPIO_PIN_SET);
    HAL_GPIO_WritePin(GPIOF, (uint16_t)(1U << PIN_LED1_PIN), GPIO_PIN_SET);
}

void board_led_set(int led_index, int on)
{
    uint16_t pin;
    GPIO_PinState st;

#ifdef M0_STAGE_PF9_PROBE
    /* 仅测试固件：PF9 只作阶段1/2 探针输出，调度后锁定指示不再驱动它，避免污染波形。 */
    if (led_index == 0)
    {
        return;
    }
#endif

    if (led_index == 0)
    {
        pin = (uint16_t)(1U << PIN_LED0_PIN);
    }
    else
    {
        pin = (uint16_t)(1U << PIN_LED1_PIN);
    }

    /* PIN_LED_ON_LEVEL == 0：on -> RESET(低)，off -> SET(高)。 */
    st = on ? GPIO_PIN_RESET : GPIO_PIN_SET;
    HAL_GPIO_WritePin(GPIOF, pin, st);
}
