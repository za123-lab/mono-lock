# firmware/third_party —— 第三方内核与驱动（vendored）

本目录存放目标固件所依赖、已锁定版本的第三方源码。均按开源许可证随工程分发，
仅保留实际编译所需的子集（白名单），不引入示例、工程模板或第二份内核。

## FreeRTOS-Kernel（`freertos/`）

- 版本：**V11.3.3**，固定提交 `89592801dd8b73329a7583719b7e3567b50910e5`
  （`https://github.com/FreeRTOS/FreeRTOS-Kernel`，MIT，见 `freertos/LICENSE.md`）。
- 编入白名单：`tasks.c`、`queue.c`、`list.c`、`port/port.c`（`portable/RVDS/ARM_CM4F`，Keil ARMCC5）、
  `port/portmacro.h`、`include/*.h`。
- 排除：`heap_*.c`（全部静态分配，`configSUPPORT_DYNAMIC_ALLOCATION=0`）、`stream_buffer.c`、
  `event_groups.c`、`timers.c`（`configUSE_TIMERS=0`）、其他移植层与示例。

## STM32CubeF4 HAL + CMSIS（`stm32cubef4/`）

- 版本：STM32CubeF4 **v1.27.1**，tag 对应提交 `52757b5e33259a088509a777a9e3a5b971194c7d`；
  HAL Driver **1.8.1**（`https://github.com/STMicroelectronics/STM32CubeF4`，BSD-3-Clause，
  见 `stm32cubef4/Drivers/STM32F4xx_HAL_Driver/LICENSE.md`）。
- CMSIS：随 CubeF4 自带的 **CMSIS 5**（`Drivers/CMSIS/Include` 与
  `Drivers/CMSIS/Device/ST/STM32F4xx/Include`），含 `cmsis_armcc.h`，兼容 ARMCC5。
- HAL 头（`Drivers/STM32F4xx_HAL_Driver/Inc/*.h` 含 `Legacy/`）全量；源文件按需裁剪为：
  `hal, hal_cortex, hal_rcc, hal_rcc_ex, hal_gpio, hal_tim, hal_tim_ex, hal_pwr, hal_pwr_ex,
  hal_dma, hal_dma_ex, hal_flash, hal_flash_ex, hal_flash_ramfunc, hal_i2c, hal_i2c_ex,
  hal_spi, hal_rtc, hal_rtc_ex`。
  新增外设时再补对应 `Src/*.c`，并在 `firmware/include/stm32f4xx_hal_conf.h` 打开对应模块宏。
- 20261223-02 补充说明：I2C1(24C02)、SPI1(W25Q128)、RTC/LSE 的 BSP 使用上述 HAL 驱动，不再另写
  裸寄存器外设时序。这五个源文件取自本地完整 CubeF4 v1.27.1 副本（`_scratch/cubef4`，包元数据
  `FW.F4.1.27.1`）且与仓库已有 HAL 头的摘要一致；不引入示例、模板或第二份 HAL。
- 复制后的文件 SHA-256（`Salt` 追溯用）：
  - `stm32f4xx_hal_i2c.c` `9436BAECFBA800006B53D36A5CC97D01B324F17B5D18A756CD0B49A602E39EE4`
  - `stm32f4xx_hal_i2c_ex.c` `6F0863AAF210E9F446F194C34035B59B7DE4AD617743E7E94A0F7A4232C96596`
  - `stm32f4xx_hal_spi.c` `F60E3F365B0C2A5006390405858E7B56A0E67D91C479FE4DA70F07A0121E76EE`
  - `stm32f4xx_hal_rtc.c` `056F29A29601CC5E12A746CF22784C81D0C863697690C43DA85B7B10619C0B08`
  - `stm32f4xx_hal_rtc_ex.c` `F2C6BEF999AF4F348CA4A8E147DDDB86E69F77608330CF2F1BAC9B207D5224F9`

## 与 DFP CMSIS 4.2.0 的共存

工程保留 DFP 1.0.8 的启动文件与 `system_stm32f4xx.c`（时钟/PLL_M=8），但 **CMSIS 头统一取
本目录的 CMSIS5**：`lock.uvprojx` 的包含路径把 `stm32cubef4/.../CMSIS/Device/...` 与
`CMSIS/Include` 放在最前，覆盖 DFP 同名旧头（include guard 防重复定义）。