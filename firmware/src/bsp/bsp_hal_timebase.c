/*
 * TIM6 1ms 时基 —— 供 HAL 使用；SysTick 专供 FreeRTOS 内核。
 *
 * 依据：ST HAL TIM timebase 模板（stm32f4xx_hal_timebase_tim_template.c）
 *       与 docs/14-FreeRTOS接入规范.md §2.1。
 * 要点：覆盖 HAL 弱实现 HAL_InitTick / HAL_SuspendTick / HAL_ResumeTick；
 *       TIM6_DAC_IRQHandler 内调用 HAL_TIM_IRQHandler，周期回调只对 TIM6 调一次 HAL_IncTick。
 *       SysTick 不在此配置，由 FreeRTOS 端口接管，二者互不双计数。
 */
#include "stm32f4xx_hal.h"

TIM_HandleTypeDef htim6; /* TIM6 时基句柄（H1 登记，占用 TIM6_DAC 中断） */

HAL_StatusTypeDef HAL_InitTick(uint32_t TickPriority)
{
    RCC_ClkInitTypeDef clkconfig;
    uint32_t uwTimclock = 0U;
    uint32_t uwAPB1Prescaler = 0U;
    uint32_t uwPrescalerValue = 0U;
    uint32_t pFLatency = 0U;
    HAL_StatusTypeDef status;

    /* 使能 TIM6 时钟 */
    __HAL_RCC_TIM6_CLK_ENABLE();

    /* 读取当前时钟配置，按 APB1 分频换算 TIM6 计数时钟 */
    HAL_RCC_GetClockConfig(&clkconfig, &pFLatency);
    uwAPB1Prescaler = clkconfig.APB1CLKDivider;
    if (uwAPB1Prescaler == RCC_HCLK_DIV1)
    {
        uwTimclock = HAL_RCC_GetPCLK1Freq();
    }
    else
    {
        uwTimclock = 2U * HAL_RCC_GetPCLK1Freq();
    }

    /* 预分频到 1MHz 计数时钟 */
    uwPrescalerValue = (uint32_t)((uwTimclock / 1000000U) - 1U);

    /* 配置 TIM6 为 1ms 更新事件 */
    htim6.Instance = TIM6;
    htim6.Init.Period = (1000000U / 1000U) - 1U;
    htim6.Init.Prescaler = uwPrescalerValue;
    htim6.Init.ClockDivision = 0U;
    htim6.Init.CounterMode = TIM_COUNTERMODE_UP;
    htim6.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;

    status = HAL_TIM_Base_Init(&htim6);
    if (status == HAL_OK)
    {
        /*
         * TIM_Base_SetConfig() 通过 EGR.UG 产生一次更新事件并置 SR.UIF；
         * 在使能更新中断前清掉该软件触发的挂起标志，避免 HAL_InitTick 返回后
         * 立即多计 1 tick（HAL_Init / HAL_RCC_ClockConfig 各调用一次）。
         * 是否实际产生过额外 tick 仍以实板读 SR/EGR/UG 与 HAL 增量为准，此处不预扣。
         */
        __HAL_TIM_CLEAR_FLAG(&htim6, TIM_FLAG_UPDATE);
#ifdef M0_TIM6_DEBUG_FREEZE
        /* 仅独立登记的对照构建定义：调试器 halt 时冻结 TIM6 计数（DBGMCU->APB1FZ bit4）。 */
        __HAL_DBGMCU_FREEZE_TIM6();
#endif
        status = HAL_TIM_Base_Start_IT(&htim6);
        if (status == HAL_OK)
        {
            if (TickPriority < (1UL << __NVIC_PRIO_BITS))
            {
                HAL_NVIC_SetPriority(TIM6_DAC_IRQn, TickPriority, 0U);
                uwTickPrio = TickPriority;
            }
            else
            {
                status = HAL_ERROR;
            }
            HAL_NVIC_EnableIRQ(TIM6_DAC_IRQn);
        }
    }

    return status;
}

void HAL_SuspendTick(void)
{
    __HAL_TIM_DISABLE_IT(&htim6, TIM_IT_UPDATE);
}

/*
 * 在启动调度器前把 HAL 毫秒计数原点清零，供阶段1/2 启动测量完成后与内核 tick 对齐。
 * 调用时调度器尚未启动、无 HAL 延时在途；仅清除已置起的挂起更新标志并复位计数器。
 */
void bsp_hal_timebase_reset_tick(void)
{
    uint32_t primask = __get_PRIMASK();

    __disable_irq();
    uwTick = 0U;
    __HAL_TIM_CLEAR_FLAG(&htim6, TIM_FLAG_UPDATE);
    htim6.Instance->CNT = 0U;
    if (primask == 0U)
    {
        __enable_irq();
    }
}

void HAL_ResumeTick(void)
{
    __HAL_TIM_ENABLE_IT(&htim6, TIM_IT_UPDATE);
}

/* 周期回调：只对 TIM6 推进 HAL 毫秒计数，避免其它定时器误触发。 */
void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim)
{
    if (htim->Instance == TIM6)
    {
        HAL_IncTick();
    }
}

/* TIM6 全局中断入口（启动文件同名弱向量由此强定义覆盖）。 */
void TIM6_DAC_IRQHandler(void)
{
    HAL_TIM_IRQHandler(&htim6);
}
