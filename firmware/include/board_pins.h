#ifndef BOARD_PINS_H
#define BOARD_PINS_H

#include "stm32f4xx.h"

/*
 * GEC-M4 (STM32F407ZET6) verified on-board pins.
 * Source: docs/03-引脚分配表.md and 资料/GEC-M4原理图2016-07-29.pdf.
 * Only board-verified pins belong here; external module pins are still
 * marked "草案待核" and must not be added until checked on hardware.
 */

/* LED0 (D1 / locked, red on the actual board): VDD3V3 -> 330R -> LED -> PF9, active low. */
#define PIN_LED0_PORT GPIOF
#define PIN_LED0_PIN 9u
#define PIN_LED0_MASK (1UL << PIN_LED0_PIN)

/* LED1 (D2 / unlocked, red on the actual board too): VDD3V3 -> 330R -> LED -> PF10, active low. */
#define PIN_LED1_PORT GPIOF
#define PIN_LED1_PIN 10u
#define PIN_LED1_MASK (1UL << PIN_LED1_PIN)

/* LEDs sink current into the MCU pin: 0 lights the LED, 1 turns it off. */
#define PIN_LED_ON_LEVEL 0u

/* Buzzer: PF8 drives S8050 NPN base through 1K, active high. */
#define PIN_BEEP_PORT GPIOF
#define PIN_BEEP_PIN 8u
#define PIN_BEEP_MASK (1UL << PIN_BEEP_PIN)
#define PIN_BEEP_ON_LEVEL 1u

/* User keys: pulled up to VDD3V3, pressing connects the pin to GND. */
#define PIN_KEY0_PORT GPIOA
#define PIN_KEY0_PIN 0u
#define PIN_KEY1_PORT GPIOE
#define PIN_KEY1_PIN 2u
#define PIN_KEY2_PORT GPIOE
#define PIN_KEY2_PIN 3u
#define PIN_KEY3_PORT GPIOE
#define PIN_KEY3_PIN 4u

#endif /* BOARD_PINS_H */
