# Keil MDK 工程（STM32F407ZET6 / GEC-M4）

本目录是目标固件的 Keil MDK 工程，当前只包含最小上板验证骨架（`firmware/src/main.c`）：
按 GEC-M4 原理图交替点亮 `PF9`（LED0/D1）和 `PF10`（LED1/D2），用于确认
Keil 编译链接、J-Link SWD 下载、8 MHz HSE 时钟配置和板卡引脚。实板确认 D1/D2 两颗 LED 均为红色。

> 这不是 v6 电子锁应用固件。锁控业务、FreeRTOS 和联网仍按
> [docs/10](../docs/10-现代化改造任务书.md)、[docs/14](../docs/14-FreeRTOS接入规范.md) 实施。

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

`../include/board_pins.h` 仅收录 `docs/03-引脚分配表.md` 中状态为“板载已核”的引脚：

- LED0：D1，PF9，VDD3V3 → 330R → LED → PF9，低电平点亮，实板为红色。
- LED1：D2，PF10，VDD3V3 → 330R → LED → PF10，低电平点亮，实板同为红色。
- BEEP：PF8，经 S8050 NPN 三极管驱动，高电平有效（尚未实测）。
- KEY0~3：PA0 / PE2 / PE3 / PE4，低有效。

## 5. 后续迁移注意

- FreeRTOS 目标端口应从 GCC `portable/GCC/ARM_CM4F` 改为 ARMCC/RVDS `portable/RVDS/ARM_CM4F`，并同步 [docs/14](../docs/14-FreeRTOS接入规范.md)。
- 当前 `firmware/platformio.ini` 仅保留历史骨架和 `native` 主机测试配置，不再作为目标固件构建入口。
- 本目录尚未接入 HAL 驱动、FreeRTOS、锁控业务或联网，不得据此宣称 v6 固件功能或实板业务验收完成。
