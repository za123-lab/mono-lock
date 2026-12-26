/*
 * 4x4 薄膜矩阵键盘 BSP 实现：行开漏逐行拉低、列上拉输入。
 * 引脚映射与注意事项见 bsp_keypad.h（docs/03 §键盘、docs/19 §A）。
 */
#include "stm32f4xx_hal.h"
#include "bsp_keypad.h"

#define KPAD_ROW_COUNT 4U
#define KPAD_COL_COUNT 4U

/* 行 R1..R4（输出开漏）。R3 于 2026-12-26 由 PE6(P8-15) 迁到 PG15(P8-7)。 */
static GPIO_TypeDef *const s_row_port[KPAD_ROW_COUNT] = { GPIOB, GPIOE, GPIOG, GPIOA };
static const uint16_t s_row_pin[KPAD_ROW_COUNT] = {
    GPIO_PIN_6,  /* R1 = PB6  */
    GPIO_PIN_5,  /* R2 = PE5  */
    GPIO_PIN_15, /* R3 = PG15 */
    GPIO_PIN_6   /* R4 = PA6  */
};

/* 列 C1..C4（输入上拉，均在 GPIOC）。 */
static const uint16_t s_col_pin[KPAD_COL_COUNT] = {
    GPIO_PIN_7,  /* C1 = PC7  */
    GPIO_PIN_8,  /* C2 = PC8  */
    GPIO_PIN_9,  /* C3 = PC9  */
    GPIO_PIN_11  /* C4 = PC11 */
};

/* 微秒级短延时：优先用 DWT CYCCNT（clock_probe_init 已开启）；未开启时退化为计次循环。 */
static void kpad_delay_us(uint32_t us)
{
    if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0U)
    {
        uint32_t start = DWT->CYCCNT;
        uint32_t cycles = us * (SystemCoreClock / 1000000U);

        while ((uint32_t)(DWT->CYCCNT - start) < cycles)
        {
        }
    }
    else
    {
        volatile uint32_t n = us * 30U;

        while (n > 0U)
        {
            n--;
        }
    }
}

void bsp_keypad_init(void)
{
    GPIO_InitTypeDef gpio = {0};
    uint32_t i;

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOE_CLK_ENABLE();
    __HAL_RCC_GPIOG_CLK_ENABLE();

    /* 先把行输出寄存器置高（释放），再切到开漏输出，避免切换瞬间把行拉低。 */
    for (i = 0U; i < KPAD_ROW_COUNT; i++)
    {
        s_row_port[i]->BSRR = (uint32_t)s_row_pin[i];
    }

    for (i = 0U; i < KPAD_ROW_COUNT; i++)
    {
        gpio.Pin = s_row_pin[i];
        gpio.Mode = GPIO_MODE_OUTPUT_OD;
        gpio.Pull = GPIO_PULLUP;
        gpio.Speed = GPIO_SPEED_FREQ_LOW;
        HAL_GPIO_Init(s_row_port[i], &gpio);
    }

    gpio.Mode = GPIO_MODE_INPUT;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    for (i = 0U; i < KPAD_COL_COUNT; i++)
    {
        gpio.Pin = s_col_pin[i];
        HAL_GPIO_Init(GPIOC, &gpio);
    }
}

uint16_t bsp_keypad_scan(void)
{
    uint16_t mask = 0U;
    uint32_t r;
    uint32_t c;

    for (r = 0U; r < KPAD_ROW_COUNT; r++)
    {
        /* 仅当前行拉低，其余行保持释放（高阻 + 上拉）。 */
        s_row_port[r]->BSRR = ((uint32_t)s_row_pin[r] << 16);
        kpad_delay_us(50U);

        for (c = 0U; c < KPAD_COL_COUNT; c++)
        {
            if ((GPIOC->IDR & s_col_pin[c]) == 0U)
            {
                mask |= (uint16_t)(1U << (r * KPAD_COL_COUNT + c));
            }
        }

        /* 释放当前行并留出恢复时间，避免行间串扰。 */
        s_row_port[r]->BSRR = (uint32_t)s_row_pin[r];
        kpad_delay_us(20U);
    }

    return mask;
}
