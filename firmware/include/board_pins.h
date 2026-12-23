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

/*
 * EEPROM 24C02 on I2C1. Source: docs/03-引脚分配表.md §1 "板载固定资源":
 *   I2C1_SCL = PB8, I2C1_SDA = PB9, 7-bit address 0x50 (板载已核).
 * The same bus also carries MPU6050 (0x68, reserved) and WM8978 (0x1A, 草案待核);
 * only 0x50 is ever addressed by this firmware.
 */
#define PIN_I2C1_SCL_PORT GPIOB
#define PIN_I2C1_SCL_PIN 8u
#define PIN_I2C1_SCL_MASK (1UL << PIN_I2C1_SCL_PIN)
#define PIN_I2C1_SDA_PORT GPIOB
#define PIN_I2C1_SDA_PIN 9u
#define PIN_I2C1_SDA_MASK (1UL << PIN_I2C1_SDA_PIN)

/*
 * W25Q128 on SPI1. Source: docs/03-引脚分配表.md §1 "板载固定资源":
 *   SPI1_SCK = PB3, SPI1_MISO = PB4, SPI1_MOSI = PB5, F_CS = PB14 (板载已核).
 * SPI1 is shared with the NRF24L01 and RC522 sockets; this BSP only ever
 * selects the Flash (PB14) and never configures the other slaves.
 * PB3/PB4 are JTDO/JTRST after reset: they are switched to AF5 (SPI1) here,
 * which releases JTAG; PA13/PA14 (SWDIO/SWCLK) are left untouched so SWD and
 * J-Link stay usable. STM32F4 has no AFIO->MAPR; the SWJ selection is part of
 * the GPIO alternate-function configuration (RM0090 "Debug support").
 */
#define PIN_SPI1_SCK_PORT GPIOB
#define PIN_SPI1_SCK_PIN 3u
#define PIN_SPI1_SCK_MASK (1UL << PIN_SPI1_SCK_PIN)
#define PIN_SPI1_MISO_PORT GPIOB
#define PIN_SPI1_MISO_PIN 4u
#define PIN_SPI1_MISO_MASK (1UL << PIN_SPI1_MISO_PIN)
#define PIN_SPI1_MOSI_PORT GPIOB
#define PIN_SPI1_MOSI_PIN 5u
#define PIN_SPI1_MOSI_MASK (1UL << PIN_SPI1_MOSI_PIN)
#define PIN_SPI1_CS_PORT GPIOB
#define PIN_SPI1_CS_PIN 14u
#define PIN_SPI1_CS_MASK (1UL << PIN_SPI1_CS_PIN)

#endif /* BOARD_PINS_H */
