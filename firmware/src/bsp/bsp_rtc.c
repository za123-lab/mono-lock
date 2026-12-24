/*
 * RTC BSP：LSE 32.768 kHz -> RTC 日历（1 Hz），HAL 驱动（stm32f4xx_hal_rtc.c/_ex.c）。
 *
 * 为什么用 HAL：仓库已锁定 CubeF4 v1.27.1 的 HAL RTC 源；HAL_RTC_Init 处理 24 小时制、
 * 预分频与备份域解锁，HAL_RTC_SetTime/SetDate/GetTime/GetDate 处理影子寄存器同步。
 * 为什么不定义 HAL_RTC_MspInit：本 BSP 是 RTC 的唯一使用者，直接完成 RCC/后备域配置，
 * 避免弱回调被其他模块覆盖；HAL_RTC_Init 调用的弱 MspInit 为空实现。
 * 预分频：LSE=32768 Hz，AsynchPrediv=127（/128 -> 256 Hz），SynchPrediv=255（/256 -> 1 Hz）。
 * 日历换算复用纯 C 的 rtc_time.c，不引入 time.h / newlib。
 */
#include "bsp_rtc.h"

#include "rtc_time.h"
#include "stm32f4xx_hal.h"

#define BSP_RTC_BKP_MAGIC 0x32F2u
#define BSP_RTC_BKP_REG   RTC_BKP_DR0
#define BSP_RTC_UNIX_BASE 946684800UL /* 2000-01-01T00:00:00Z，用于由 Unix 秒求星期 */

static RTC_HandleTypeDef s_hrtc;
static int s_rtc_inited = 0;

volatile uint32_t g_bsp_rtc_lse_ready = 0u;
volatile uint32_t g_bsp_rtc_first_init = 0u;
volatile uint32_t g_bsp_rtc_magic_before = 0u;
volatile uint32_t g_bsp_rtc_set_count = 0u;
volatile uint32_t g_bsp_rtc_get_count = 0u;
volatile uint32_t g_bsp_rtc_err_count = 0u;

/* 由 Unix 秒计算 HAL 星期（1=周一 .. 7=周日）；2000-01-01 为周六。 */
static uint8_t bsp_rtc_weekday_from_unix(uint32_t unix_sec)
{
    uint32_t days = (unix_sec - BSP_RTC_UNIX_BASE) / 86400UL;

    return (uint8_t)(((days + 5UL) % 7UL) + 1UL);
}

/* 调用方需已解锁后备域写访问；不判 s_rtc_inited（init 内部首次写入也走这里）。 */
static int bsp_rtc_set_unix_inner(uint32_t unix_sec)
{
    RTC_TimeTypeDef t;
    RTC_DateTypeDef d;
    uint32_t y = 0u, mo = 0u, day = 0u, h = 0u, mi = 0u, s = 0u;

    if (rtc_time_from_unix(unix_sec, &y, &mo, &day, &h, &mi, &s) != RTC_TIME_OK)
    {
        return BSP_RTC_ERR_RANGE;
    }

    t.Hours = (uint8_t)h;
    t.Minutes = (uint8_t)mi;
    t.Seconds = (uint8_t)s;
    t.TimeFormat = RTC_HOURFORMAT_24;
    t.SubSeconds = 0u;
    t.SecondFraction = 0u;
    t.DayLightSaving = RTC_DAYLIGHTSAVING_NONE;
    t.StoreOperation = RTC_STOREOPERATION_RESET;

    d.Year = (uint8_t)(y - 2000U);
    d.Month = (uint8_t)mo;
    d.Date = (uint8_t)day;
    d.WeekDay = bsp_rtc_weekday_from_unix(unix_sec);

    /* HAL 要求先写时间再写日期；两次都需在备份域写访问已使能时进行。 */
    if (HAL_RTC_SetTime(&s_hrtc, &t, RTC_FORMAT_BIN) != HAL_OK)
    {
        g_bsp_rtc_err_count++;
        return BSP_RTC_ERR_HAL;
    }
    if (HAL_RTC_SetDate(&s_hrtc, &d, RTC_FORMAT_BIN) != HAL_OK)
    {
        g_bsp_rtc_err_count++;
        return BSP_RTC_ERR_HAL;
    }
    g_bsp_rtc_set_count++;
    return 0;
}

int bsp_rtc_init(void)
{
    RCC_OscInitTypeDef osc = {0};
    RCC_PeriphCLKInitTypeDef pclk = {0};
    uint32_t magic;
    int rc;

    if (s_rtc_inited != 0)
    {
        return 0;
    }

    __HAL_RCC_PWR_CLK_ENABLE();
    HAL_PWR_EnableBkUpAccess();

    /* 1) 启动 LSE（PC14/PC15），HAL 按 LSE_STARTUP_TIMEOUT 等 LSERDY。 */
    osc.OscillatorType = RCC_OSCILLATORTYPE_LSE;
    osc.LSEState = RCC_LSE_ON;
    osc.PLL.PLLState = RCC_PLL_NONE;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK)
    {
        g_bsp_rtc_err_count++;
        return BSP_RTC_ERR_LSE;
    }
    g_bsp_rtc_lse_ready = 1u;

    /* 2) RTC 时钟源选 LSE 并使能 RTC 时钟。 */
    pclk.PeriphClockSelection = RCC_PERIPHCLK_RTC;
    pclk.RTCClockSelection = RCC_RTCCLKSOURCE_LSE;
    if (HAL_RCCEx_PeriphCLKConfig(&pclk) != HAL_OK)
    {
        g_bsp_rtc_err_count++;
        return BSP_RTC_ERR_CLK;
    }
    __HAL_RCC_RTC_ENABLE();

    /* 3) 填好句柄并读后备域标记：标记有效说明日历已由 LSE 驱动并在走。
     *    HAL_RTC_Init 每次都会进入初始化模式并重写 PRER，使亚秒计数清零，
     *    当前秒被拉长、单次复位最多损失约 1 s（20261224-11 实测复现）；
     *    因此仅在标记无效（首次上电或后备域丢失）时才调用 HAL_RTC_Init。 */
    s_hrtc.Instance = RTC;
    s_hrtc.Init.HourFormat = RTC_HOURFORMAT_24;
    s_hrtc.Init.AsynchPrediv = 127u;
    s_hrtc.Init.SynchPrediv = 255u;
    s_hrtc.Init.OutPut = RTC_OUTPUT_DISABLE;
    s_hrtc.Init.OutPutPolarity = RTC_OUTPUT_POLARITY_HIGH;
    s_hrtc.Init.OutPutType = RTC_OUTPUT_TYPE_OPENDRAIN;
    magic = HAL_RTCEx_BKUPRead(&s_hrtc, BSP_RTC_BKP_REG);
    g_bsp_rtc_magic_before = magic;
    if (magic == BSP_RTC_BKP_MAGIC)
    {
        s_hrtc.State = HAL_RTC_STATE_READY;
        s_rtc_inited = 1;
        return 0;
    }

    /* 4) 标记无效：初始化 RTC 外设（24h、1 Hz 预分频）并写测量基准（非可信时间）。 */
    if (HAL_RTC_Init(&s_hrtc) != HAL_OK)
    {
        g_bsp_rtc_err_count++;
        return BSP_RTC_ERR_HAL;
    }
    rc = bsp_rtc_set_unix_inner(BSP_RTC_BASELINE_UNIX);
    if (rc != 0)
    {
        return rc;
    }
    HAL_RTCEx_BKUPWrite(&s_hrtc, BSP_RTC_BKP_REG, BSP_RTC_BKP_MAGIC);
    g_bsp_rtc_first_init = 1u;

    s_rtc_inited = 1;
    return 0;
}

int bsp_rtc_get_unix(uint32_t *out)
{
    RTC_TimeTypeDef t = {0};
    RTC_DateTypeDef d = {0};
    uint32_t sec = 0u;
    int rc;

    if (out == NULL)
    {
        return BSP_RTC_ERR_ARG;
    }
    if (s_rtc_inited == 0)
    {
        return BSP_RTC_ERR_INIT;
    }

    /* HAL 约定：先 GetTime 再 GetDate，Date 读取时才锁存同一秒的日历影子寄存器。 */
    if (HAL_RTC_GetTime(&s_hrtc, &t, RTC_FORMAT_BIN) != HAL_OK)
    {
        g_bsp_rtc_err_count++;
        return BSP_RTC_ERR_HAL;
    }
    if (HAL_RTC_GetDate(&s_hrtc, &d, RTC_FORMAT_BIN) != HAL_OK)
    {
        g_bsp_rtc_err_count++;
        return BSP_RTC_ERR_HAL;
    }

    rc = rtc_time_to_unix(2000u + (uint32_t)d.Year, (uint32_t)d.Month, (uint32_t)d.Date,
                          (uint32_t)t.Hours, (uint32_t)t.Minutes, (uint32_t)t.Seconds, &sec);
    if (rc != RTC_TIME_OK)
    {
        g_bsp_rtc_err_count++;
        return BSP_RTC_ERR_RANGE;
    }

    *out = sec;
    g_bsp_rtc_get_count++;
    return 0;
}

int bsp_rtc_set_unix(uint32_t unix_sec)
{
    if (s_rtc_inited == 0)
    {
        return BSP_RTC_ERR_INIT;
    }
    if ((unix_sec < 946684800UL) || (unix_sec > 4102444799UL))
    {
        return BSP_RTC_ERR_RANGE;
    }
    HAL_PWR_EnableBkUpAccess();
    return bsp_rtc_set_unix_inner(unix_sec);
}
