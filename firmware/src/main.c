/*
 * Minimal GEC-M4 / STM32F407ZET6 bring-up firmware for Keil MDK.
 * Blinks LED0 and LED1 alternately (active low, see board_pins.h) so the
 * 8 MHz HSE -> 168 MHz PLL clock and SWD/J-Link toolchain can be verified.
 * This is a build/flash skeleton, not the v6 lock application.
 */

#include "stm32f4xx.h"
#include "board_pins.h"
#include "lock_protocol.h"

#if LOCK_PROTOCOL_VERSION != 6u
#error "lock_protocol.h version mismatch"
#endif

/* Readable by a debugger to confirm the main loop is running. */
volatile uint32_t g_fw_heartbeat;

static void gpio_init(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOFEN;
    (void)RCC->AHB1ENR;

    GPIOF->MODER &= ~((3UL << (PIN_LED0_PIN * 2u)) | (3UL << (PIN_LED1_PIN * 2u)));
    GPIOF->MODER |= (1UL << (PIN_LED0_PIN * 2u)) | (1UL << (PIN_LED1_PIN * 2u));
    GPIOF->OTYPER &= ~(PIN_LED0_MASK | PIN_LED1_MASK);
    GPIOF->PUPDR &= ~((3UL << (PIN_LED0_PIN * 2u)) | (3UL << (PIN_LED1_PIN * 2u)));

    /* Both LEDs start off (active low -> drive high). */
    GPIOF->BSRRL = (uint16_t)(PIN_LED0_MASK | PIN_LED1_MASK);
}

static void systick_init(void)
{
    SystemCoreClockUpdate();
    SysTick->LOAD = (SystemCoreClock / 1000u) - 1u;
    SysTick->VAL = 0u;
    SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_ENABLE_Msk;
}

static void delay_ms(uint32_t ms)
{
    while (ms-- > 0u) {
        while ((SysTick->CTRL & SysTick_CTRL_COUNTFLAG_Msk) == 0u) {
        }
    }
}

static void led_write(uint32_t mask, uint8_t on)
{
    uint8_t level = on ? (uint8_t)PIN_LED_ON_LEVEL
                       : (uint8_t)(PIN_LED_ON_LEVEL != 0u ? 0u : 1u);
    if (level != 0u) {
        GPIOF->BSRRL = (uint16_t)mask;
    } else {
        GPIOF->BSRRH = (uint16_t)mask;
    }
}

int main(void)
{
    gpio_init();
    systick_init();

    for (;;) {
        led_write(PIN_LED0_MASK, 1u);
        led_write(PIN_LED1_MASK, 0u);
        g_fw_heartbeat++;
        delay_ms(500u);

        led_write(PIN_LED0_MASK, 0u);
        led_write(PIN_LED1_MASK, 1u);
        g_fw_heartbeat++;
        delay_ms(500u);
    }
}
