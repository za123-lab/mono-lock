#if defined(M2_RFID) || defined(LOCK_INTEG)
/*
 * RC522 读卡器 BSP 实现（仅 M2_RFID 验证构建）。引脚与时序边界见 bsp_rfid.h。
 * 整个文件受 M2_RFID 宏保护：默认构建为空翻译单元，不配置 PG6/PG7。
 */
#include "stm32f4xx_hal.h"
#include "bsp_rfid.h"
#include "bsp_spi1.h"

#define RFID_CS_PORT   GPIOG
#define RFID_CS_PIN    GPIO_PIN_7   /* PG7 = NSS/SDA（U13-4），草案待核 */
#define RFID_RST_PORT  GPIOG
#define RFID_RST_PIN   GPIO_PIN_6   /* PG6 = RST（U13-3），草案待核 */

#define BSP_RFID_RST_ACTIVE_LOW 1   /* MFRC522 NRSTPD 低有效；实测相反则改 0 */
#define BSP_RFID_SPI_TIMEOUT_MS 100u

static void rfid_cs(void *ctx, int active)
{
    (void)ctx;
    /* 片选低有效：active=1 拉低选中，0 拉高释放。 */
    HAL_GPIO_WritePin(RFID_CS_PORT, (uint16_t)RFID_CS_PIN,
                      (active != 0) ? GPIO_PIN_RESET : GPIO_PIN_SET);
}

static int rfid_transfer(void *ctx, const uint8_t *tx, uint8_t *rx, uint16_t len)
{
    SPI_HandleTypeDef *hspi;

    (void)ctx;
    hspi = (SPI_HandleTypeDef *)bsp_spi1_ctx();
    if ((hspi == NULL) || (tx == NULL) || (rx == NULL) || (len == 0u))
    {
        return -1;
    }
    return (HAL_SPI_TransmitReceive(hspi, (uint8_t *)tx, rx, len, BSP_RFID_SPI_TIMEOUT_MS) == HAL_OK)
               ? 0
               : -1;
}

static uint32_t rfid_millis(void *ctx)
{
    (void)ctx;
    return HAL_GetTick();
}

static const rc522_bus_t s_rfid_bus =
{
    rfid_cs,
    rfid_transfer,
    rfid_millis
};

void bsp_rfid_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOG_CLK_ENABLE();

    /* 先把片选与复位预置到“未选中/工作”电平，再切输出，避免上电毛刺误选/误复位。 */
    HAL_GPIO_WritePin(RFID_CS_PORT, (uint16_t)RFID_CS_PIN, GPIO_PIN_SET);  /* CS 高=未选中 */
#if (BSP_RFID_RST_ACTIVE_LOW != 0)
    HAL_GPIO_WritePin(RFID_RST_PORT, (uint16_t)RFID_RST_PIN, GPIO_PIN_RESET); /* RST 低=复位中 */
#else
    HAL_GPIO_WritePin(RFID_RST_PORT, (uint16_t)RFID_RST_PIN, GPIO_PIN_SET);
#endif

    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_HIGH;
    gpio.Alternate = 0u;

    gpio.Pin = (uint32_t)RFID_CS_PIN;
    HAL_GPIO_Init(RFID_CS_PORT, &gpio);
    gpio.Pin = (uint32_t)RFID_RST_PIN;
    HAL_GPIO_Init(RFID_RST_PORT, &gpio);

    HAL_GPIO_WritePin(RFID_CS_PORT, (uint16_t)RFID_CS_PIN, GPIO_PIN_SET); /* 未选中 */

    /* 复位脉冲：保持复位约 2ms 后释放到工作电平。 */
#if (BSP_RFID_RST_ACTIVE_LOW != 0)
    HAL_GPIO_WritePin(RFID_RST_PORT, (uint16_t)RFID_RST_PIN, GPIO_PIN_RESET);
#else
    HAL_GPIO_WritePin(RFID_RST_PORT, (uint16_t)RFID_RST_PIN, GPIO_PIN_SET);
#endif
    HAL_Delay(2u);
#if (BSP_RFID_RST_ACTIVE_LOW != 0)
    HAL_GPIO_WritePin(RFID_RST_PORT, (uint16_t)RFID_RST_PIN, GPIO_PIN_SET);
#else
    HAL_GPIO_WritePin(RFID_RST_PORT, (uint16_t)RFID_RST_PIN, GPIO_PIN_RESET);
#endif
    HAL_Delay(2u);
}

const rc522_bus_t *bsp_rfid_bus(void)
{
    return &s_rfid_bus;
}

void *bsp_rfid_ctx(void)
{
    return NULL;
}

void bsp_rfid_cs_deassert(void)
{
    HAL_GPIO_WritePin(RFID_CS_PORT, (uint16_t)RFID_CS_PIN, GPIO_PIN_SET);
}
#endif /* M2_RFID */
