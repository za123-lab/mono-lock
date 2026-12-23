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
  hal_dma, hal_dma_ex, hal_flash, hal_flash_ex, hal_flash_ramfunc`。
  新增外设时再补对应 `Src/*.c`，并在 `firmware/include/stm32f4xx_hal_conf.h` 打开对应模块宏。

## 与 DFP CMSIS 4.2.0 的共存

工程保留 DFP 1.0.8 的启动文件与 `system_stm32f4xx.c`（时钟/PLL_M=8），但 **CMSIS 头统一取
本目录的 CMSIS5**：`lock.uvprojx` 的包含路径把 `stm32cubef4/.../CMSIS/Device/...` 与
`CMSIS/Include` 放在最前，覆盖 DFP 同名旧头（include guard 防重复定义）。