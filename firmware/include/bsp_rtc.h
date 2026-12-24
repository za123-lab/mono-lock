/*
 * RTC BSP（HAL 驱动，LSE 32.768 kHz -> RTC 1 Hz 日历，PC14/PC15 板载已核）。
 *
 * 依据：docs/03-引脚分配表.md（LSE 32.768 kHz PC14/PC15，RTC 供临时 PIN 与证书校时）；
 *       docs/17 P1 第 3 项（查 LSE 起振、RTC 秒递增、10 分钟偏差与复位保持）；
 *       docs/11 §2（RTC 只参与绝对时间业务，禁止与内核 tick 直接相减）。
 *
 * 后备域（VBAT 纽扣电池）用 RTC_BKP_DR0 存“已初始化”标记：
 *   - 标记无效视为后备域首次上电：写入固定基准时间 2026-01-01T00:00:00Z 并置标记。
 *     该基准仅用于 M1 走时/复位保持测量，不代表可信时间；可信时间由网关校时并另记。
 *   - 标记有效：不重写时间，复位或断电（有 VBAT）后日历继续走。
 *
 * 错误码（均为负值）：
 *   BSP_RTC_ERR_ARG     入参为空
 *   BSP_RTC_ERR_INIT    尚未成功初始化 / 前置 init 失败
 *   BSP_RTC_ERR_LSE     LSE 起振超时或 HAL_RCC_OscConfig 失败
 *   BSP_RTC_ERR_CLK     RTC 时钟源选择失败（HAL_RCCEx_PeriphCLKConfig）
 *   BSP_RTC_ERR_HAL     HAL_RTC_Init / SetTime / SetDate / GetTime / GetDate 失败
 *   BSP_RTC_ERR_RANGE   日历值超出 2000..2099 或非法（rtc_time 换算失败）
 */
#ifndef BSP_RTC_H
#define BSP_RTC_H

#include <stdint.h>

#define BSP_RTC_ERR_ARG    (-1)
#define BSP_RTC_ERR_INIT   (-2)
#define BSP_RTC_ERR_LSE    (-3)
#define BSP_RTC_ERR_CLK    (-4)
#define BSP_RTC_ERR_HAL    (-5)
#define BSP_RTC_ERR_RANGE  (-6)

/* 首次上电写入的测量基准：2026-01-01T00:00:00Z（非可信时间，仅 M1 自检用）。 */
#define BSP_RTC_BASELINE_UNIX 1767225600UL

/*
 * 初始化 LSE 与 RTC（幂等）。会打开 PWR 时钟与后备域写访问。
 * 0=成功；负值见上方错误码。LSE 起振等待由 HAL 按 LSE_STARTUP_TIMEOUT(5000 ms) 超时，
 * 调度器启动后调用时最长可能阻塞约 5 s（仅 LSE 故障时）。
 */
int bsp_rtc_init(void);

/* 读当前 UTC 秒（先 HAL_RTC_GetTime 后 HAL_RTC_GetDate 保证同一时刻）。0=成功。 */
int bsp_rtc_get_unix(uint32_t *out);

/* 写 UTC 秒（用于网关校时/自检基准设置）。0=成功；越界或未初始化返回负值。 */
int bsp_rtc_set_unix(uint32_t unix_sec);

/* J-Link 可读诊断计数（只增不减，用于核对调用/失败次数）。 */
extern volatile uint32_t g_bsp_rtc_lse_ready;    /* 1=LSE 已就绪 */
extern volatile uint32_t g_bsp_rtc_first_init;   /* 1=本次启动发现后备域标记无效并写入基准 */
extern volatile uint32_t g_bsp_rtc_magic_before; /* 初始化时读到的 RTC_BKP_DR0 原值 */
extern volatile uint32_t g_bsp_rtc_set_count;    /* bsp_rtc_set_unix 成功次数 */
extern volatile uint32_t g_bsp_rtc_get_count;    /* bsp_rtc_get_unix 成功次数 */
extern volatile uint32_t g_bsp_rtc_err_count;    /* 任一路径失败次数 */

#endif /* BSP_RTC_H */
