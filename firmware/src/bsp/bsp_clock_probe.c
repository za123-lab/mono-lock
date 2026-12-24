/*
 * 三阶段时基测量（T18）：用 DWT CYCCNT 作周期参考，测每个 tick 的 CPU 周期数。
 * 阶段1：HAL_Init 后（RTE SystemInit 已把系统切到 HSE 8MHz→PLL 168MHz，内核未启动，
 *        仅 HAL 毫秒计数运行；不是 HSI 16MHz 原始时钟）。
 * 阶段2：SystemClock_Config 再次配置/切换后（同样 HSE/PLL 168MHz，TIM6 已按新时钟重配）。
 * 阶段3：调度后（HAL 与内核各一 tick 源，均在 168MHz）。
 * 频率 = 实测/配置核心频率（本工程为 168MHz）/ 每 tick 周期数；阶段1不能按 HSI 16MHz 解释。
 *
 * 采样边界（20261224-03 修正）：先等待下一个 tick 边界再取 c0/t0，窗口退出时把满足条件的
 * 同一次 tick 读取作为 t1 并立即取 c1，dt 只用该 t1。旧实现从任意相位起算、并在 c1 之后
 * 再读一次 tick，50 tick 窗口会因起点相位或退出口再+1 tick 出现约 -1/50（2%）的偏低
 * （0x283A1≈168000×50/51 与此吻合）。修正只改测量方法，不改变 T18 判据，也不替代
 * 示波器/逻辑分析仪的独立参考。
 */
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "h1_io.h"
#ifdef M0_STAGE_PF9_PROBE
#include "board_pins.h"
#endif

volatile uint32_t g_stage1_cpt;
volatile uint32_t g_stage2_cpt;
volatile uint32_t g_stage3_cpt;
volatile uint32_t g_stage3_kcpt;

void clock_probe_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

#ifdef M0_STAGE_PF9_PROBE
/*
 * 仅测试固件（编译定义 M0_STAGE_PF9_PROBE）：把已核 PF9（LED0，低有效）当独立可观测
 * 输出，供示波器/逻辑分析仪测阶段窗口。调度后锁定指示不驱动 PF9（见 bsp_led.c），
 * 避免与阶段探针波形混淆。正常运行镜像不编译本段，不改变镜像摘要。
 */
void clock_probe_pf9_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOF_CLK_ENABLE();
    PIN_LED0_PORT->BSRR = (uint32_t)PIN_LED0_MASK; /* 高=灭，避免切输出时毛刺点亮 */
    gpio.Pin = (uint16_t)PIN_LED0_MASK;
    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(PIN_LED0_PORT, &gpio);
}

void clock_probe_pf9_window(uint32_t half_ticks, uint32_t edges)
{
    uint32_t prev;
    uint32_t i;

    if (half_ticks == 0U)
    {
        return;
    }
    prev = (uint32_t)HAL_GetTick();
    for (i = 0U; i < edges; i++)
    {
        while ((uint32_t)(HAL_GetTick() - prev) < half_ticks)
        {
        }
        prev = (uint32_t)HAL_GetTick();
        PIN_LED0_PORT->ODR ^= (uint32_t)PIN_LED0_MASK;
    }
}
#endif

uint32_t clock_probe_hal_cpt(uint32_t n_ticks)
{
    uint32_t c0;
    uint32_t t0;
    uint32_t t1;
    uint32_t c1;
    uint32_t dt;

    if (n_ticks == 0U)
    {
        return 0U;
    }

    /* 对齐到下一个 HAL tick 边界：消除起点相位带来的最多约 1 tick 偏低。 */
    t0 = (uint32_t)HAL_GetTick();
    while ((uint32_t)(HAL_GetTick() - t0) == 0U)
    {
    }
    t0 = (uint32_t)HAL_GetTick();
    c0 = DWT->CYCCNT;

    /* 退出循环的同一次 tick 读取保存为 t1，随后立即取 c1，不再二次读取 dt。 */
    t1 = t0;
    while ((uint32_t)(t1 - t0) < n_ticks)
    {
        t1 = (uint32_t)HAL_GetTick();
    }
    c1 = DWT->CYCCNT;
    dt = (uint32_t)(t1 - t0);

    return (dt == 0U) ? 0U : ((c1 - c0) / dt);
}

uint32_t clock_probe_kernel_cpt(uint32_t n_ticks)
{
    uint32_t c0;
    uint32_t t0;
    uint32_t t1;
    uint32_t c1;
    uint32_t dt;

    if (n_ticks == 0U)
    {
        return 0U;
    }

    /* 对齐到下一个内核 SysTick 边界；退出时 t1 与 c1 取同一时刻附近，dt 不再二次读取。 */
    t0 = (uint32_t)xTaskGetTickCount();
    while ((uint32_t)(xTaskGetTickCount() - t0) == 0U)
    {
    }
    t0 = (uint32_t)xTaskGetTickCount();
    c0 = DWT->CYCCNT;

    t1 = t0;
    while ((uint32_t)(t1 - t0) < n_ticks)
    {
        t1 = (uint32_t)xTaskGetTickCount();
    }
    c1 = DWT->CYCCNT;
    dt = (uint32_t)(t1 - t0);

    return (dt == 0U) ? 0U : ((c1 - c0) / dt);
}
