/*
 * GEC-M4 / STM32F407ZET6 —— v6 电子锁目标固件入口（RT1 + H1 第一阶段）。
 *
 * 启动顺序：
 *   0. 启动文件先调用 SystemInit()（RTE system_stm32f4xx.c 的 SetSysClock）：HSE 8MHz → PLL 168MHz。
 *   1. HAL_Init()：Flash 预取、NVIC 分组、TIM6 1ms 时基（此时时钟已是上一步的 HSE/PLL）。
 *   2. 阶段1 计时（DWT）：记录 HAL_Init 后每 HAL tick 的 CPU 周期数。
 *   3. SystemClock_Config()：按相同参数再次配置 HSE 8MHz → PLL 168MHz；HAL_RCC_ClockConfig 重配 TIM6。
 *   4. 阶段2 计时：记录再次配置时钟后每 HAL tick 周期数。
 *   5. 初始化蜂鸣器、四键、USART1(DMA/IDLE)、板载双灯。
 *   6. rtos_app_start()：创建 RT1 与 H1 任务并启动调度器（内部含阶段3 计时）。
 *
 * 当前仅调度骨架 + 模拟输出 + H1 板级 IO 自检，未接真实门禁与锁驱动。
 */
#include "stm32f4xx_hal.h"
#include "board_pins.h"
#include "lock_protocol.h"
#include "rtos_app.h"
#include "h1_io.h"

#if LOCK_PROTOCOL_VERSION != 6u
#error "lock_protocol.h version mismatch"
#endif

extern void vAssertCalled( const char * pcFile, unsigned long ulLine );

static void SystemClock_Config(void);

int main(void)
{
    if (HAL_Init() != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }

#ifdef M0_STAGE_PF9_PROBE
    /* 仅测试固件：PF9 作为阶段1/2 独立可观测输出，须在测量前配置为输出（空闲高=灭）。 */
    clock_probe_pf9_init();
#endif
    /* T18 阶段1：HAL 初始化后（SystemInit 已配置 HSE/PLL，内核调度器未启动，仅 HAL 毫秒计数）。 */
    clock_probe_init();
    g_stage1_cpt = clock_probe_hal_cpt(50U);
#ifdef M0_STAGE_PF9_PROBE
    /* 阶段1 窗口：4 次 PF9 翻转，间隔 100 HAL tick（标称 100 ms），供外部仪器测周期。 */
    clock_probe_pf9_window(100U, 4U);
#endif

    /* 切换到 168MHz。 */
    SystemClock_Config();

    /* T18 阶段2：PLL 切换后。 */
    g_stage2_cpt = clock_probe_hal_cpt(50U);
#ifdef M0_STAGE_PF9_PROBE
    /* 阶段2 窗口：同样 4 次翻转、间隔 100 HAL tick；结束后保持高电平（灭）。 */
    clock_probe_pf9_window(100U, 4U);
#endif

    /* H1 板级外设。 */
    bsp_beep_init();
    bsp_keys_init();
    bsp_uart1_init();

    /* 板载双灯（先灭）。 */
    board_leds_init();

    /* 创建任务并启动调度器（阶段3 计时在 Health 首次运行完成）。 */
    rtos_app_start();

    for (;;)
    {
    }
}

static void SystemClock_Config(void)
{
    RCC_OscInitTypeDef RCC_OscInitStruct = {0};
    RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

    RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    RCC_OscInitStruct.HSEState = RCC_HSE_ON;
    RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
    RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
    RCC_OscInitStruct.PLL.PLLM = 8U;
    RCC_OscInitStruct.PLL.PLLN = 336U;
    RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
    RCC_OscInitStruct.PLL.PLLQ = 7U;
    if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }

    RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK |
                                  RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
    RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV4;
    RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV2;
    if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_5) != HAL_OK)
    {
        vAssertCalled(__FILE__, __LINE__);
    }
}
