/*
 * I2C1 BSP：PB8=SCL / PB9=SDA，AF4 开漏，100 kHz；只访问 24C02 (0x50)。
 *
 * 为什么用 HAL：仓库已锁定 CubeF4 v1.27.1 的 HAL I2C 源（stm32f4xx_hal_i2c.c/_ex.c），
 * 由 HAL 生成 100 kHz 时序、处理 START/ADDR/AF 标志与超时，BSP 不再手写位时序。
 * 为什么不定义 HAL_I2C_MspInit：本 BSP 负责唯一使用的 I2C1 时钟/GPIO，直接在 init 中
 * 完成，避免 MspInit 被其他模块意外覆盖；HAL_I2C_Init 调用的弱 MspInit 为空实现。
 * 超时全部用毫秒传给 HAL，不使用 HAL_Delay，也不做无界等待。
 */
#include "bsp_i2c1.h"

#include "FreeRTOS.h"
#include "task.h"
#include "board_pins.h"
#include "stm32f4xx_hal.h"

/* AT24C02 7 位地址 0x50 左移成 HAL 需要的 8 位写地址（0xA0）。 */
#define BSP_I2C1_24C02_ADDR8 ((uint16_t)((uint16_t)AT24C02_ADDR_7BIT << 1))

static I2C_HandleTypeDef s_hi2c1;
static int s_i2c1_inited = 0;
static int s_recover_read;

volatile uint32_t g_bsp_i2c1_nack_count = 0u;
volatile uint32_t g_bsp_i2c1_timeout_count = 0u;
volatile uint32_t g_bsp_i2c1_err_count = 0u;

/*
 * 写周期等待（tWR=5 ms）。
 * 调度器运行中：vTaskDelay 让出 CPU，符合 docs/02 §3.2「禁用 HAL_Delay 和忙等」，
 *   并避免在任务上下文空转 5 ms 拖延低优先级任务和回锁截止检查。
 * 调度器尚未启动：仅在启动期诊断写路径可能出现，退回 DWT 周期计数有界忙等；
 *   前提是 bsp_i2c1_init() 已打开 CYCCNTENA，未打开时直接返回以免死循环。
 * M1 自检只读探测路径（len==0）不经过本函数；M1_SELFTEST 写测的页写路径会经过，
 * 此时任务已运行，走 vTaskDelay 分支（5 ms/页）。
 */
static void bsp_i2c1_dwt_enable(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0u;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

static void bsp_i2c1_delay_ms(void *ctx, uint32_t ms)
{
    (void)ctx;

    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
    {
        vTaskDelay(pdMS_TO_TICKS(ms));
        return;
    }

    if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) == 0u)
    {
        return;
    }
    while (ms > 0u)
    {
        uint32_t cycles_per_ms = SystemCoreClock / 1000u;
        uint32_t start;

        if (cycles_per_ms == 0u)
        {
            return;
        }
        start = DWT->CYCCNT;
        while ((uint32_t)(DWT->CYCCNT - start) < cycles_per_ms)
        {
            /* 有界忙等：约 1 ms；SystemCoreClock 由 HAL_RCC_ClockConfig 更新。 */
        }
        ms--;
    }
}

/*
 * 把 HAL 状态归一为 AT24C02 错误码：
 *   AF  -> NACK（从机未应答/写周期内未就绪）
 *   TIMEOUT 位 -> TIMEOUT
 *   其余 -> BUS
 * 注意 HAL_I2C_IsDeviceReady 在“无 ACK”时清 AF 后返回 HAL_ERROR、ErrorCode 为 NONE，
 * 因此探测路径额外把 HAL_ERROR + 无错误码视为 NACK（见 bsp_i2c1_probe_map）。
 */
static int bsp_i2c1_map_io(HAL_StatusTypeDef status, uint32_t error_code)
{
    if (status == HAL_OK)
    {
        return AT24C02_OK;
    }
    if ((error_code & HAL_I2C_ERROR_AF) != 0u)
    {
        g_bsp_i2c1_nack_count++;
        return AT24C02_ERR_NACK;
    }
    if ((status == HAL_TIMEOUT) || ((error_code & HAL_I2C_ERROR_TIMEOUT) != 0u))
    {
        g_bsp_i2c1_timeout_count++;
        return AT24C02_ERR_TIMEOUT;
    }
    g_bsp_i2c1_err_count++;
    return AT24C02_ERR_BUS;
}

static int bsp_i2c1_map_probe(HAL_StatusTypeDef status, uint32_t error_code)
{
    if (status == HAL_OK)
    {
        return AT24C02_OK;
    }
    if ((error_code & HAL_I2C_ERROR_AF) != 0u)
    {
        g_bsp_i2c1_nack_count++;
        return AT24C02_ERR_NACK;
    }
    if ((status == HAL_TIMEOUT) || ((error_code & HAL_I2C_ERROR_TIMEOUT) != 0u))
    {
        g_bsp_i2c1_timeout_count++;
        return AT24C02_ERR_TIMEOUT;
    }
    /*
     * IsDeviceReady 对“地址无 ACK”返回 HAL_ERROR 且 ErrorCode 为 NONE
     * （AF 在返回前已被清除，见 HAL 源 3510-3535 行）；该路径是正常的 NACK 探测结果。
     */
    if ((status == HAL_ERROR) && (error_code == HAL_I2C_ERROR_NONE))
    {
        g_bsp_i2c1_nack_count++;
        return AT24C02_ERR_NACK;
    }
    g_bsp_i2c1_err_count++;
    return AT24C02_ERR_BUS;
}

static int bsp_i2c1_bus_write(void *ctx, uint8_t mem_addr, const uint8_t *data, uint16_t len)
{
    I2C_HandleTypeDef *hi2c = (I2C_HandleTypeDef *)ctx;
    HAL_StatusTypeDef status;
    uint32_t error_code;

    if (hi2c == NULL)
    {
        return AT24C02_ERR_ARG;
    }

    if (len == 0u)
    {
        /*
         * at24c02_probe() 的路径：只发从机地址检查 ACK，不写存储单元。
         * 不扫描其他地址，不触碰 MPU6050/WM8978。
         */
        status = HAL_I2C_IsDeviceReady(hi2c, BSP_I2C1_24C02_ADDR8,
                                       BSP_I2C1_PROBE_TRIALS, BSP_I2C1_PROBE_TIMEOUT_MS);
        error_code = hi2c->ErrorCode;
        return bsp_i2c1_map_probe(status, error_code);
    }

    if (data == NULL)
    {
        return AT24C02_ERR_ARG;
    }

    status = HAL_I2C_Mem_Write(hi2c, BSP_I2C1_24C02_ADDR8, (uint16_t)mem_addr,
                               I2C_MEMADD_SIZE_8BIT, (uint8_t *)data, len,
                               BSP_I2C1_TIMEOUT_MS);
    error_code = hi2c->ErrorCode;
    return bsp_i2c1_map_io(status, error_code);
}

static int bsp_i2c1_bus_read(void *ctx, uint8_t mem_addr, uint8_t *data, uint16_t len)
{
    I2C_HandleTypeDef *hi2c = (I2C_HandleTypeDef *)ctx;
    HAL_StatusTypeDef status;
    uint32_t error_code;

    if ((hi2c == NULL) || (data == NULL) || (len == 0u))
    {
        return AT24C02_ERR_ARG;
    }

    status = HAL_I2C_Mem_Read(hi2c, BSP_I2C1_24C02_ADDR8, (uint16_t)mem_addr,
                              I2C_MEMADD_SIZE_8BIT, data, len, BSP_I2C1_TIMEOUT_MS);
    error_code = hi2c->ErrorCode;
    if (status != HAL_OK) { s_recover_read = 1; }
    return bsp_i2c1_map_io(status, error_code);
}

static const at24c02_bus_t s_i2c1_bus =
{
    bsp_i2c1_bus_write,
    bsp_i2c1_bus_read,
    bsp_i2c1_delay_ms
};

/* Only on a failed read, before the next configuration load, with the
 * Net task owning the bus. Release a slave left mid-byte on power loss.
 * Open drain only. Never clock a held-low SCL or issue an EEPROM write. */
static int recover_config_bus(void)
{
    GPIO_InitTypeDef pins = {0};
    const uint16_t scl = PIN_I2C1_SCL_MASK, sda = PIN_I2C1_SDA_MASK;
    unsigned i;
    __HAL_RCC_I2C1_FORCE_RESET();
    __HAL_RCC_I2C1_RELEASE_RESET();
    HAL_GPIO_WritePin(GPIOB, scl | sda, GPIO_PIN_SET);
    pins.Pin = scl | sda;
    pins.Mode = GPIO_MODE_OUTPUT_OD;
    pins.Pull = GPIO_PULLUP;
    pins.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOB, &pins);
    bsp_i2c1_delay_ms(NULL, 1u);
    for (i=0u; i<9u && HAL_GPIO_ReadPin(GPIOB,sda)==GPIO_PIN_RESET; ++i)
    {
        if (HAL_GPIO_ReadPin(GPIOB,scl)==GPIO_PIN_RESET) { return -1; }
        HAL_GPIO_WritePin(GPIOB,scl,GPIO_PIN_RESET);
        bsp_i2c1_delay_ms(NULL, 1u);
        HAL_GPIO_WritePin(GPIOB,scl,GPIO_PIN_SET);
        bsp_i2c1_delay_ms(NULL, 1u);
    }
    if (HAL_GPIO_ReadPin(GPIOB,scl)==GPIO_PIN_RESET ||
        HAL_GPIO_ReadPin(GPIOB,sda)==GPIO_PIN_RESET) { return -1; }
    /* STOP after the last clock. */
    HAL_GPIO_WritePin(GPIOB,scl,GPIO_PIN_RESET);
    HAL_GPIO_WritePin(GPIOB,sda,GPIO_PIN_RESET);
    bsp_i2c1_delay_ms(NULL, 1u);
    HAL_GPIO_WritePin(GPIOB,scl,GPIO_PIN_SET);
    bsp_i2c1_delay_ms(NULL, 1u);
    HAL_GPIO_WritePin(GPIOB,sda,GPIO_PIN_SET);
    bsp_i2c1_delay_ms(NULL, 1u);
    return 0;
}

int bsp_i2c1_init(void)
{
    GPIO_InitTypeDef gpio;
    HAL_StatusTypeDef status;

    if (s_recover_read != 0)
    {
        s_i2c1_inited = 0;
        if (recover_config_bus() != 0) { return -1; }
        s_recover_read = 0;
    }
    if (s_i2c1_inited != 0)
    {
        return 0;
    }

    /* 先使能外设与 GPIO 时钟，再配置引脚；HAL_I2C_Init 会再次使能 I2C 时钟无副作用。 */
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_I2C1_CLK_ENABLE();

    gpio.Pin = (uint32_t)PIN_I2C1_SCL_MASK | (uint32_t)PIN_I2C1_SDA_MASK;
    gpio.Mode = GPIO_MODE_AF_OD;    /* I2C 必须开漏；高电平靠上拉 */
    gpio.Pull = GPIO_PULLUP;        /* 内部弱上拉兜底，板载外部上拉仍为主 */
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF4_I2C1;
    HAL_GPIO_Init(GPIOB, &gpio);

    bsp_i2c1_dwt_enable();

    s_hi2c1.Instance = I2C1;
    s_hi2c1.Init.ClockSpeed = 100000u;                  /* 100 kHz 标准模式 */
    s_hi2c1.Init.DutyCycle = I2C_DUTYCYCLE_2;           /* 标准模式无意义，填默认值 */
    s_hi2c1.Init.OwnAddress1 = 0u;                      /* 主机模式，不从机应答 */
    s_hi2c1.Init.AddressingMode = I2C_ADDRESSINGMODE_7BIT;
    s_hi2c1.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
    s_hi2c1.Init.OwnAddress2 = 0u;
    s_hi2c1.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
    s_hi2c1.Init.NoStretchMode = I2C_NOSTRETCH_DISABLE;

    status = HAL_I2C_Init(&s_hi2c1);
    if (status != HAL_OK)
    {
        s_i2c1_inited = 0;
        return -1;
    }

    s_i2c1_inited = 1;
    return 0;
}

const at24c02_bus_t *bsp_i2c1_bus(void)
{
    return &s_i2c1_bus;
}

void *bsp_i2c1_ctx(void)
{
    return &s_hi2c1;
}
