/*
 * SPI1 BSP：PB3=SCK / PB4=MISO / PB5=MOSI (AF5)，PB14=F_CS（GPIO 输出，低有效）。
 *
 * 为什么用 HAL：仓库已锁定 CubeF4 v1.27.1 的 HAL SPI 源，由 HAL 处理每字节 TXE/RXNE、
 * 主时钟生成与毫秒超时；BSP 不再手写 SCK/MOSI 翻转时序。
 * 为什么没有 __HAL_AFIO_REMAP_SWJ_NOJTAG / AFIO->MAPR：那是 STM32F1 的机制；STM32F4
 * 没有 AFIO，JTAG/SWD 复用由 GPIO 的 AFR 选择（见 RM0090 Debug support）。把 PB3
 * (JTDO) / PB4 (JTRST) 配成 AF5 即从 JTAG 功能释放，PA13/PA14 保持复位后的 SWD
 * (AF0, 上拉)，代码不修改它们。这是“释放 JTAG、保留 SWD”在 F4 上的等价实现。
 * 为什么不定义 HAL_SPI_MspInit：本 BSP 直接负责唯一使用的 SPI1 时钟/GPIO，避免与
 * 其他未来的 SPI BSP 争夺弱回调；HAL_SPI_Init 调用的弱 MspInit 为空实现。
 */
#include "bsp_spi1.h"

#include "board_pins.h"
#include "stm32f4xx_hal.h"

static SPI_HandleTypeDef s_hspi1;
static int s_spi1_inited = 0;

volatile uint32_t g_bsp_spi1_short_count = 0u;
volatile uint32_t g_bsp_spi1_err_count = 0u;

static void bsp_spi1_cs_set(int active)
{
    /* 片选低有效：active=1 拉低选中 Flash，active=0 拉高释放。 */
    HAL_GPIO_WritePin(PIN_SPI1_CS_PORT, (uint16_t)PIN_SPI1_CS_MASK,
                      (active != 0) ? GPIO_PIN_RESET : GPIO_PIN_SET);
}

static void bsp_spi1_bus_cs(void *ctx, int active)
{
    (void)ctx;
    bsp_spi1_cs_set(active);
}

static int bsp_spi1_bus_transfer(void *ctx, const uint8_t *tx, uint8_t *rx, uint16_t len)
{
    SPI_HandleTypeDef *hspi = (SPI_HandleTypeDef *)ctx;
    HAL_StatusTypeDef status;

    if ((hspi == NULL) || (tx == NULL) || (rx == NULL) || (len == 0u))
    {
        return W25Q128_ERR_ARG;
    }

    status = HAL_SPI_TransmitReceive(hspi, (uint8_t *)tx, rx, len, BSP_SPI1_TIMEOUT_MS);
    if (status == HAL_OK)
    {
        return W25Q128_OK;
    }
    if (status == HAL_TIMEOUT)
    {
        /*
         * HAL 在未收完全部字节时返回 TIMEOUT：驱动按短包处理并释放 CS；剩余位可能
         * 仍在移位，恢复策略由上层 Bus 任务决定（见 docs/11 §3 事务失败处理）。
         */
        g_bsp_spi1_short_count++;
        return W25Q128_ERR_SHORT;
    }
    g_bsp_spi1_err_count++;
    return W25Q128_ERR_BUS;
}

static uint32_t bsp_spi1_bus_millis(void *ctx)
{
    (void)ctx;
    return HAL_GetTick(); /* TIM6 1 ms 时基，HAL_Init 后即运行（见 bsp_hal_timebase.c） */
}

static const w25q128_bus_t s_spi1_bus =
{
    bsp_spi1_bus_cs,
    bsp_spi1_bus_transfer,
    bsp_spi1_bus_millis
};

int bsp_spi1_init(void)
{
    GPIO_InitTypeDef gpio;
    HAL_StatusTypeDef status;

    if (s_spi1_inited != 0)
    {
        return 0;
    }

    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_SPI1_CLK_ENABLE();

    /*
     * 先把 PB14 预置高再设为输出，避免初始化瞬间产生低脉冲误选 Flash。
     * CS 由本 BSP 软件控制（HAL 配置 NSS_SOFT）；SPI1 的其他从设备 (NRF24L01/RC522)
     * 不在本里程碑范围内，其片选不被本 BSP 触碰。
     */
    HAL_GPIO_WritePin(PIN_SPI1_CS_PORT, (uint16_t)PIN_SPI1_CS_MASK, GPIO_PIN_SET);
    gpio.Pin = (uint32_t)PIN_SPI1_CS_MASK;
    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_HIGH;
    gpio.Alternate = 0u;
    HAL_GPIO_Init(PIN_SPI1_CS_PORT, &gpio);
    HAL_GPIO_WritePin(PIN_SPI1_CS_PORT, (uint16_t)PIN_SPI1_CS_MASK, GPIO_PIN_SET);

    /*
     * PB3/PB4/PB5 -> AF5 SPI1。PB3/PB4 复位默认 AF0 (JTDO/JTRST)；改成 AF5 即释放
     * JTAG 供 SPI1 使用。PA13/PA14 (SWDIO/SWCLK) 保持复位默认，不在这里重配，
     * 因此 SWD 调试/J-Link 下载仍可用。若调试器仍停在旧 JTAG 连接，用 connect
     * under reset 重连即可。
     */
    gpio.Pin = (uint32_t)PIN_SPI1_SCK_MASK | (uint32_t)PIN_SPI1_MISO_MASK |
               (uint32_t)PIN_SPI1_MOSI_MASK;
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_NOPULL; /* 板上 SPI1 网络已有上拉；不启用内部上下拉避免分压 */
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF5_SPI1;
    HAL_GPIO_Init(GPIOB, &gpio);

    s_hspi1.Instance = SPI1;
    s_hspi1.Init.Mode = SPI_MODE_MASTER;
    s_hspi1.Init.Direction = SPI_DIRECTION_2LINES;
    s_hspi1.Init.DataSize = SPI_DATASIZE_8BIT;
    s_hspi1.Init.CLKPolarity = SPI_POLARITY_LOW;   /* 模式 0：CPOL=0 */
    s_hspi1.Init.CLKPhase = SPI_PHASE_1EDGE;        /* 模式 0：CPHA=0，第 1 边沿采样 */
    s_hspi1.Init.NSS = SPI_NSS_SOFT;                /* 片选由软件 GPIO PB14 控制 */
    s_hspi1.Init.BaudRatePrescaler = SPI_BAUDRATEPRESCALER_32; /* 84 MHz/32=2.625 MHz */
    s_hspi1.Init.FirstBit = SPI_FIRSTBIT_MSB;
    s_hspi1.Init.TIMode = SPI_TIMODE_DISABLE;
    s_hspi1.Init.CRCCalculation = SPI_CRCCALCULATION_DISABLE;
    s_hspi1.Init.CRCPolynomial = 7u;

    status = HAL_SPI_Init(&s_hspi1);
    if (status != HAL_OK)
    {
        s_spi1_inited = 0;
        return -1;
    }

    s_spi1_inited = 1;
    return 0;
}

const w25q128_bus_t *bsp_spi1_bus(void)
{
    return &s_spi1_bus;
}

void *bsp_spi1_ctx(void)
{
    return &s_hspi1;
}
