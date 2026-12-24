/*
 * 三阶段时基测量（T18）：用 DWT CYCCNT 作周期参考，测每个 tick 的 CPU 周期数。
 * 阶段1：HAL_Init 后（RTE SystemInit 已把系统切到 HSE 8MHz→PLL 168MHz，内核未启动，
 *        仅 HAL 毫秒计数运行；不是 HSI 16MHz 原始时钟）。
 * 阶段2：SystemClock_Config 再次配置/切换后（同样 HSE/PLL 168MHz，TIM6 已按新时钟重配）。
 * 阶段3：调度后（HAL 与内核各一 tick 源，均在 168MHz）。
 * 频率 = 实测/配置核心频率（本工程为 168MHz）/ 每 tick 周期数；阶段1不能按 HSI 16MHz 解释。
 */
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "h1_io.h"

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

uint32_t clock_probe_hal_cpt(uint32_t n_ticks)
{
    uint32_t c0;
    uint32_t t0;
    uint32_t c1;
    uint32_t dt;

    if (n_ticks == 0U)
    {
        return 0U;
    }

    c0 = DWT->CYCCNT;
    t0 = (uint32_t)HAL_GetTick();
    while ((uint32_t)(HAL_GetTick() - t0) < n_ticks)
    {
    }
    c1 = DWT->CYCCNT;
    dt = (uint32_t)(HAL_GetTick() - t0);

    return (dt == 0U) ? 0U : ((c1 - c0) / dt);
}

uint32_t clock_probe_kernel_cpt(uint32_t n_ticks)
{
    uint32_t c0;
    uint32_t t0;
    uint32_t c1;
    uint32_t dt;

    if (n_ticks == 0U)
    {
        return 0U;
    }

    c0 = DWT->CYCCNT;
    t0 = (uint32_t)xTaskGetTickCount();
    while ((uint32_t)(xTaskGetTickCount() - t0) < n_ticks)
    {
    }
    c1 = DWT->CYCCNT;
    dt = (uint32_t)(xTaskGetTickCount() - t0);

    return (dt == 0U) ? 0U : ((c1 - c0) / dt);
}
