# Keil MDK 工程（STM32F407ZET6 / GEC-M4）

本目录是目标固件的 Keil MDK 工程，已由最小 LED 骨架升级为 **RT1 FreeRTOS 最小系统**：
FreeRTOS-Kernel V11.3.3（RVDS/ARM_CM4F 端口）+ STM32CubeF4 HAL 1.8.1 驱动，SysTick 专供内核、
TIM6 提供 HAL 独立 1ms 时基；运行 Lock、Health、Event、Uart、Input 五个静态应用任务。板载双灯（PF9/PF10，实板红色）作模拟输出：LED0=锁定空闲常亮、LED1=模拟开锁输出（合成请求触发，保持 5s 后自动撤销，期内重复请求不续期）。HSE 8MHz 经 PLL 配置为 168MHz。

> 仍是 v6 应用前的调度骨架：**尚无锁控业务、存储与联网**，输出仅为板载指示灯/模拟输出，
> 不得据此宣称门禁功能。业务与联网按 [docs/10](../../docs/10-现代化改造任务书.md)、
> [docs/14](../../docs/14-FreeRTOS接入规范.md) 继续实施。

## 1. 工程配置

| 项目 | 值 |
|---|---|
| 器件 | `STM32F407ZE`（STM32F407ZET6，LQFP144，512 KB Flash / 128 KB SRAM / 64 KB CCM） |
| 工具链 | Keil MDK-ARM v5.14，ARMCC V5.05u1（ARM Compiler 5） |
| 器件包 | Keil STM32F4xx DFP 1.0.8，ARM CMSIS 4.2.0 |
| Flash / RAM | IROM `0x08000000` / `0x80000`；IRAM `0x20000000` / `0x20000`；CCM `0x10000000` / `0x10000`（已配置，当前骨架未使用） |
| 时钟 | HSE 8 MHz（PH0/PH1），`HSE_VALUE=8000000`，`PLL_M=8` → SYSCLK 168 MHz |
| 下载器 | J-Link SWD（`Segger\JL2CM3.dll`，SWD，1 MHz） |
| Flash 算法 | `STM32F4xx_512.FLM`，起始 `0x08000000`，大小 `0x80000` |
| 宏定义 | `STM32F40_41xxx,HSE_VALUE=8000000` |

关键文件：

- `lock.uvprojx`：Keil 工程（器件、存储布局、ARMCC 选项、RTE 组件）。
- `lock.uvoptx`：调试/下载选项（J-Link SWD、`STM32F4xx_512.FLM`）。已被 `.gitignore` 例外跟踪。
- `RTE/Device/STM32F407ZE/startup_stm32f40_41xxx.s`、`system_stm32f4xx.c`：来自 DFP 的启动文件与系统初始化，
  `system_stm32f4xx.c` 的 `PLL_M` 已由默认 25 改为 8。
- `../src/main.c`、`../include/board_pins.h`、`../include/lock_protocol.h`：最小验证程序与板级引脚宏。
- 构建产物在 `Objects/`、`Listings/`（已忽略）；本机生成的 `JLinkLog.txt`、`JLinkSettings.ini` 也已忽略。

## 2. 构建

在仓库根目录执行：

```powershell
pwsh -NoProfile -File .\tools\build-keil.ps1
# 全量重建
pwsh -NoProfile -File .\tools\build-keil.ps1 -Rebuild
```

脚本通过 `UV4.exe -b/-r lock.uvprojx -t "Lock_F407ZE" -j0 -o Objects\build.log` 调用 Keil，
检查退出码（0 = 无警告，1 = 有警告，≥2 = 失败）并确认生成 `Objects\lock.axf`、`Objects\lock.hex`。
`UV4.exe` 默认取 `D:\Keil_STM32\UV4\UV4.exe`，也可用 `-Uv4Path` 或环境变量 `KEIL_UV4` 指定。

已验证（2026-12-23，中文仓库路径下）：

- 0 Error(s), 0 Warning(s)
- `Program Size: Code=924 RO-data=424 RW-data=24 ZI-data=1024`
- 生成 `firmware/mdk/Objects/lock.axf`（20,992 字节）与 `lock.hex`（3,913 字节）

同机以 `6bd9569` 的已提交固件文件在独立目录重建通过，生成的 HEX 摘要与工作目录一致。复现方法和 SHA-256 见 [05 调试记录](../../docs/05-调试记录.md)。

## 3. 下载与上板

方式一：Keil uVision 打开 `lock.uvprojx`，确认调试器为 J-Link / SWD，点击 Download（F8）。

方式二：命令行调用 Keil 下载：

```powershell
$proj = (Resolve-Path 'firmware\mdk\lock.uvprojx').Path
$log = (Resolve-Path 'firmware\mdk\Objects').Path + '\flash.log'
$p = Start-Process -FilePath 'D:\Keil_STM32\UV4\UV4.exe' `
    -ArgumentList "-f `"$proj`" -t `"Lock_F407ZE`" -j0 -o `"$log`"" -PassThru
$p.WaitForExit(60000) | Out-Null
Get-Content $log
```

方式三：J-Link Commander 脚本（先构建；`-NoBuild` 跳过构建）：

```powershell
pwsh -NoProfile -File .\tools\flash-jlink.ps1
```

J-Link Commander V4.96d 不擅长处理非 ASCII 路径，脚本会先把 hex 复制到临时英文目录再下载。
该版本命令成功时也可能返回退出码 1，脚本以输出中的 `Found Cortex-M4`、`O.K.`、
`Script processing completed` 且无错误行判定成功。

实测（2026-12-23，GEC-M4 实板 + J-Link ARM-OB）：

- J-Link 连接：`VTarget = 3.300V`，`Found SWD-DP with ID 0x2BA01477`，`Found Cortex-M4 r0p1`，`Device "STM32F407ZE" selected`。
- Keil `-f` 下载日志：`Full Chip Erase Done.Programming Done.Verify OK.Application running ...`。
- J-Link 读回：`RCC->AHB1ENR` 的 GPIOFEN 已置位，`GPIOF->MODER = 0x00140000`（PF9/PF10 输出）；
  `g_fw_heartbeat`（`0x20000000`）持续递增，`GPIOF->ODR`（`0x40021414`）在 `0x400` 与 `0x200` 间翻转，
  即 PF9/PF10 低电平交替点亮。LED 目视现象由用户确认。

## 4. 引脚依据

`../include/board_pins.h` 仅收录 [03 引脚分配表](../../docs/03-引脚分配表.md) 中状态为“板载已核”的引脚：

- LED0：D1，PF9，VDD3V3 → 330R → LED → PF9，低电平点亮，实板为红色。
- LED1：D2，PF10，VDD3V3 → 330R → LED → PF10，低电平点亮，实板同为红色。
- BEEP：PF8，经 S8050 NPN 三极管驱动，高电平有效（历史按键联动记录见 03 §5）。
- KEY0~3：PA0 / PE2 / PE3 / PE4，低有效。

## 5. 后续迁移注意

- ARMCC 5 采用 `portable/RVDS/ARM_CM4F`，接入与替换 SysTick 轮询的步骤见 [docs/14](../../docs/14-FreeRTOS接入规范.md)。
- 当前 `firmware/platformio.ini` 仅保留历史配置，主机测试用 WSL Ubuntu 的 `tools/run-native-tests.sh`，不再作为目标固件构建入口。
- 已接入 HAL 驱动与 FreeRTOS 最小系统；**锁控业务、存储与联网仍未接入**，不得据此宣称 v6 固件功能或实板业务验收完成。

## 6. FreeRTOS + HAL 最小系统（RT1）

### 依赖来源（firmware/third_party/）

| 组件 | 版本 / 提交 | 位置 |
|---|---|---|
| FreeRTOS-Kernel | V11.3.3 / `89592801dd8b73329a7583719b7e3567b50910e5`（RVDS ARM_CM4F 端口） | `firmware/third_party/freertos/` |
| STM32CubeF4 HAL | v1.27.1 / `52757b5e33259a088509a777a9e3a5b971194c7d`，HAL 1.8.1 | `firmware/third_party/stm32cubef4/Drivers/STM32F4xx_HAL_Driver/` |
| CMSIS | 5（随 CubeF4，含 `cmsis_armcc.h` 支持 ARMCC5） | `firmware/third_party/stm32cubef4/Drivers/CMSIS/` |

白名单与许可证见 `firmware/third_party/README.md`。CMSIS5 头放在包含路径最前，覆盖 DFP 旧 CMSIS4.2 同名头。

### 关键落点

- `firmware/include/FreeRTOSConfig.h`：照 docs/14 §2.1；1000Hz、全部静态分配、栈溢出检查、SysTick/PendSV/SVC 映射到端口。
- `firmware/include/stm32f4xx_hal_conf.h`：仅开 `HAL/RCC/CORTEX/GPIO/TIM/PWR/DMA/FLASH/UART` 模块（与所编 .c 一致）。
- `firmware/src/bsp/bsp_hal_timebase.c`：覆写 `HAL_InitTick/SuspendTick/ResumeTick`，`TIM6_DAC_IRQHandler`→`HAL_IncTick`（只对 TIM6）。
- `firmware/src/rtos/rtos_start.c`：创建 Lock/Health/Event 和事件队列，再经 h1_start() 创建 Uart/Input；`rtos_hooks.c`：栈溢出/断言故障停机。
- `firmware/src/main.c`：`HAL_Init()` →（用 HAL）`SystemClock_Config()` HSE8→PLL168MHz → LED → 启动调度器。**SysTick 不在 HAL 初始化**，留给内核。

### 资源与实测（2026-12-23）

- ARMCC5 全量重建：`0 Error(s) 0 Warning(s)`，`Code=53106 RO=458 RW=224 ZI=12128`。
- 实板（GEC-M4 + J-Link）：`SystemCoreClock=168MHz`、`RCC_CFGR=0x940A`(PLL)、`CPACR=0x00F00000`(FPU)、`NVIC IP[54]=0xE0`(TIM6=14)；HAL tick 与内核 tick 各约 1000/s 且不双计数；`ICSR/CFSR/HFSR=0` 无故障。
- T18 三阶段（DWT，n=50）：阶段1≈1000.0Hz、阶段2≈1000.1Hz、阶段3 HAL≈1008Hz/内核≈1012Hz。
- USART1(PA9/PA10)+DMA：RX 循环 DMA+IDLE；**FromISR 唤醒经 TX-DMA 完成中断**验证（`g_uart_isr=g_uart_wake` 递增、`timeout`≈3/s、`latency_max=0`）；RX 外部回环(3-4 短接)已验证：`g_uart_bytes` 增长、`NDTR` 递减。
- 四键(PA0/PE2/PE3/PE4) `g_key_press=[1,1,1,1]`、蜂鸣 `g_beep_on_count=4`；模拟输出 5s 撤销/重复不续期正常。
- 探针：`pwsh -NoProfile -File tools/probe-rtos.ps1`（读双时基/时钟源/健康量）。主机纯 C 用例：`bash tools/run-native-tests.sh`（WSL gcc）。

> 2026-12-24 收口：以上为 2026-12-23 旧镜像记录。M0 关闭镜像为 20261224-06（`lock.hex` SHA-256 `40a3aca2…04792970`，Code=57208，0 Error/0 Warning）；T18 已按用户调整范围关闭（四项依赖示波器/逻辑分析仪的波形与独立计时记「取消（无仪器）」不记通过，`stale/invalid` 仅主机单测），M0 复判完成并打注释标签 `v0.1.1`、合入 `main`。详见 [docs/05](../../docs/05-调试记录.md) 与 [docs/16](../../docs/16-阶段验收报告.md)。

## 7. M1 板载存储与 RTC（20261224-10 纳入，板测待验）

Keil 工程已追加 8 个源文件。**默认构建不执行任何 M1 探测**，产物 HEX 与 v0.1.1 基线逐字节一致（`40a3aca2…04792970`）：

- I²C1 / 24C02：`bsp_i2c1.c` + `drivers/at24c02.c`（PB8/PB9，100 kHz，仅 7 位地址 0x50；不扫描、不访问 MPU6050 0x68 / WM8978 0x1A）。写路径每页 5 ms：调度器运行时 `vTaskDelay`，仅探测路径不经过延时。
- SPI1 / W25Q128：`bsp_spi1.c` + `drivers/w25q128.c`（PB3/PB4/PB5 AF5、CS=PB14，模式 0、2.625 MHz；只选中 Flash，不碰 RC522 片选 PG6/PG7）。
- RTC：`bsp_rtc.c` + `app/rtc_time.c`（LSE 32.768 kHz → RTC 1 Hz，`RTC_BKP_DR0=0x32F2` 标记后备域；首次标记无效写基准 2026-01-01T00:00:00Z，仅作测量基准，不是可信时间）。
- 自检：`app/m1_selftest.c` + `app/m1_report.c`（仅 `M1_SELFTEST` 构建在 Input 任务执行，默认构建为空的调用路径）。

自检构建（只读探测，不擦写 EEPROM/Flash）：

```powershell
pwsh -NoProfile -File tools/build-keil.ps1 -Rebuild -ExtraDefines M1_SELFTEST
pwsh -NoProfile -File tools/flash-jlink.ps1 -NoBuild   # 或 Keil Download
```

- `M1_SELFTEST` 构建：0 Error/0 Warning，Code=96644 RO=608 RW=436 ZI=13852，`lock.hex` SHA-256 `bdf79fc9…8a12`；构建后 `lock.uvprojx` 的 `<Define>` 自动恢复。
- **前提：U13/RC522 已空座或隔离**（SPI1 与 Flash 共用总线，未隔离时只烧默认诊断镜像）。
- 串口 USART1 115200 8N1：启动约 0.5 s 执行一次自检，此后每 5 s 一行（与 `HB ` 心跳错开 500 ms）：

```text
M1 eep=<i32> jedec=<6hex> jrc=<i32> lse=<i32> first=<u32> rtc=<i32> sec=<u32> tick=<u32> n=<u32>
```

| 字段 | 判读 |
|---|---|
| `eep` | `0`=0x50 应答；`-2` NACK，`-3` 超时，`-4` 其他总线错误 |
| `jedec` / `jrc` | `jedec=EF4018` 且 `jrc=0` 为 W25Q128 识别通过；`jrc=-8` 为 ID 不符（`jedec` 仍显示实际值），`-6` 短包，`-7` 总线错误 |
| `lse` | `0`=LSE 起振且 RTC 初始化成功；`-3` LSE 超时，`-4` 时钟源，`-5` HAL |
| `first` | `1`=后备域首次初始化并写入基准 `sec=1767225600`；复位后应为 `0` 且 `sec` 延续 |
| `rtc` / `sec` | `rtc=0` 时 `sec` 为当前 UTC 秒；负值为读失败 |
| `tick` / `n` | HAL 毫秒 tick / 报告序号；J-Link 也可直接读 `g_m1_*` |

自检基线口径与未完成板测项见 [docs/05](../../docs/05-调试记录.md) 的 20261224-10 与 [docs/17](../../docs/17-下一步开发计划.md)。
