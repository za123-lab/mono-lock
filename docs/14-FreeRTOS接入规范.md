# 14 FreeRTOS 接入规范

| 项目 | 内容 |
|---|---|
| 文档状态 | T17 有回归记录通过；**T18 已按调整范围关闭、M0 复判完成（`v0.1.1`，2026-12-24）**；T19、T20 待验。证据范围与待验证项见 [05](05-调试记录.md) |
| 日期 | 2026-12-24（口径核对；规范条文保留） |
| 适用范围 | GEC-M4 / STM32F407ZET6，Keil MDK 工程 `firmware/mdk/lock.uvprojx`（目标 `Lock_F407ZE`） |
| 实施入口 | [10 的 RT1](archive/09-旧任务书与设计参考汇总.md)，验收见 [13 的 T17～T20](13-联调验收与发布清单.md) |

**目标固件统一使用单核抢占式 FreeRTOS。** [11](archive/09-旧任务书与设计参考汇总.md) 保持锁控状态机、存储事务和恢复规则。本篇规定这些模块怎样在任务间协作。`native` 环境保留可注入时钟的纯 C 测试。调度器只在目标环境接入，网页、Node 模拟锁和 [v6 通信协议](04-通信协议.md) 无须因此改版。

**当前实现**。Lock、Health、Event 负责模拟输出，H1 另建 Uart 和 Input，共五个应用任务。每 3 秒生成请求，空闲时激活 5 秒，活动期不续期。旧镜像的 TIM6 优先级 14 已有实测；20261224-06 镜像（`40a3aca2…04792970`）实板 6 点×2 s 与 11 帧 `hal=kern` 差 0、完整 IRQ 表、A5 逐次唤醒配对/300 ms 超时对照/整圈覆盖/错误恢复注入均已取证，T18 按调整范围关闭、M0 复判完成。四项无仪器波形/独立计时项（阶段1/2 PF9、PA9 校准定时、PF10 5 s、四键/PF8）取消不记通过；`stale/invalid` 仅主机单测；等待边界与证据详见 [05](05-调试记录.md)。下列完整任务表仍为设计目标。


## 1. RT1 接入顺序

| 步骤 | 负责人和建议文件 | 交付要求 |
|---|---|---|
| 1. 固定构建输入 | B0 维护 `firmware/mdk/` 与 `tools/run-native-tests.sh`，RT1 提供内核包与源文件白名单 | 以官方 [FreeRTOS-Kernel V11.3.3](https://github.com/FreeRTOS/FreeRTOS-Kernel/releases/tag/V11.3.3) 为接入基线。按发布页链接把构建清单固定到 `89592801dd8b73329a7583719b7e3567b50910e5`。首次拉取核对标签解析出的提交号，不一致时停止集成。保留许可证。记录平台、器件包、编译器及内核版本 |
| 2. 隔离端口 | RT1 维护 `firmware/include/FreeRTOSConfig.h` 和 `firmware/src/rtos/` | 只编译 `tasks.c`、`queue.c`、`list.c`、`portable/RVDS/ARM_CM4F/port.c`，加入内核 `include/`、该端口和项目配置头的搜索路径。只用原生 FreeRTOS API，保留 CMSIS 设备头。排除其他移植层、示例、`heap_*.c`、Cube 自带第二份内核与 CMSIS-RTOS 包装层 |
| 3. 建立时基 | H1 维护 `src/bsp/bsp_clock.c`、`bsp_hal_timebase.c` 和外设中断入口，RT1 维护内核异常映射 | 按 §2 分离 HAL 与内核时钟。检查启动文件、向量表、链接 map 和 FPU ABI。禁止两个模块同时定义同一个处理函数 |
| 4. 启动最小系统 | RT1 维护 `src/main.c`、`src/rtos/rtos_start.c`、`rtos_hooks.c` | 先运行 Lock、Health 和合成事件源，输出只接测试替身。验证任务切换、队列超时、异常入口与栈检测后再接实际驱动 |
| 5. 合并业务 | FW1 维护纯 C 状态机，H1、FW2、N1 分别实现外设、存储、网络，RT1 负责装配 | 按 §3～5 替换合成事件源，补齐全部任务。每增加一个模块重测截止时间、栈水位、队列和失败路径。不得带着替身宣称完成实板联调 |

构建时对照 [RVDS ARM_CM4F 端口](https://github.com/FreeRTOS/FreeRTOS-Kernel/tree/V11.3.3/portable/RVDS/ARM_CM4F)（Keil ARMCC 5 使用 `portable/RVDS/ARM_CM4F`）。目标为 Cortex-M4F，核对 Thumb、FPv4-SP-D16、ARMCC 目标选项 FPU2 与编译器浮点 ABI 及所链接库一致，启动代码须在调度前使能所需 FPU。禁止在 ISR 使用浮点。主机测试只构建纯业务源及替身，禁止引入 ARM 汇编或依赖 BSP。

## 2. 内核配置、中断和时间

### 2.1 配置基线

从锁定版本的 [FreeRTOSConfig.h 模板](https://github.com/FreeRTOS/FreeRTOS-Kernel/blob/V11.3.3/examples/template_configuration/FreeRTOSConfig.h) 裁剪。下表列出本项目的配置决策，实施时须补齐模板其余必需项。

| 配置项 | 接入值与理由 |
|---|---|
| `configUSE_PREEMPTION`、`configUSE_TIME_SLICING` | 均为 1。同优先级允许时间片调度，应用任务无工作时须阻塞等待 |
| `configMAX_PRIORITIES` | 8，任务优先级 0～7，数字越大越先运行 |
| `configCPU_CLOCK_HZ`、`configTICK_RATE_HZ` | 使用完成系统时钟初始化后的 `SystemCoreClock`，内核 1000 Hz。启动前核对实际频率 |
| `configTICK_TYPE_WIDTH_IN_BITS`、`configUSE_TICKLESS_IDLE` | `TICK_TYPE_WIDTH_32_BITS`、0。不再同时定义 `configUSE_16_BIT_TICKS` |
| `configSUPPORT_STATIC_ALLOCATION`、`configSUPPORT_DYNAMIC_ALLOCATION` | 1、0。使用 `xTaskCreateStatic` 和 `xQueueCreateStatic`。内核对象全部静态分配 |
| `configKERNEL_PROVIDED_STATIC_MEMORY`、`configMINIMAL_STACK_SIZE` | 1、256。使用非 MPU 端口的内核静态 Idle 存储，不再定义应用侧同名分配回调 |
| `configUSE_TIMERS`、`configUSE_TASK_NOTIFICATIONS` | 0、1。首版不启动软件定时器任务，任务通知用于唤醒。不能引用依赖定时器服务的 API |
| `INCLUDE_xTaskDelayUntil`、`INCLUDE_vTaskDelay`、`INCLUDE_uxTaskGetStackHighWaterMark` | 均为 1，支持周期调度、限时退让和栈水位采集 |
| `configCHECK_FOR_STACK_OVERFLOW`、`configCHECK_HANDLER_INSTALLATION` | 2、1。实现 `vApplicationStackOverflowHook` 和有效的 `configASSERT`，保留端口异常向量检查 |

**SysTick 只供内核使用。** 将 `vPortSVCHandler`、`xPortPendSVHandler`、`xPortSysTickHandler` 分别直接映射到 `SVC_Handler`、`PendSV_Handler`、`SysTick_Handler`。不另写同名 C 包装器。链接后确认三项最终指向本移植层，不能落到启动文件的默认处理器。

**HAL 采用 TIM6 的 1 ms 时基。** 以 [ST 的 HAL TIM 模板](https://github.com/STMicroelectronics/stm32f4xx-hal-driver/blob/master/Src/stm32f4xx_hal_timebase_tim_template.c) 为依据，覆盖弱实现 `HAL_InitTick`、`HAL_SuspendTick`、`HAL_ResumeTick`。从 HAL 初始化到系统时钟切换均核算 APB1 定时器时钟。`TIM6_DAC_IRQHandler` 处理 TIM6 更新，在相应回调只对 TIM6 调用一次 `HAL_IncTick`。不得在 SysTick 或其他定时器里再次累加。登记 TIM6 与共享 IRQ 占用，未解决冲突前禁止合入另一用途。

业务任务以调度器单调 tick 计算相对期限。用 `pdMS_TO_TICKS` 进行转换，短等待不得舍入为意外忙轮询。周期采样用 `xTaskDelayUntil`，迟到时跳过过期周期并计数。RTC 只参与绝对时间业务。禁止用 RTC 或 HAL tick 与内核 tick 直接相减。不得在 ISR 或屏蔽 TIM6 的临界区等待 HAL 超时。

### 2.2 中断优先级

按 [STM32F407 CMSIS 设备头](https://github.com/STMicroelectronics/cmsis-device-f4/blob/master/Include/stm32f407xx.h) 和 [FreeRTOS Cortex-M 规则](https://www.freertos.org/Documentation/02-Kernel/03-Supported-devices/04-Demos/ARM-Cortex/RTOS-Cortex-M3-M4) 配置。初始采用 `NVIC_PRIORITYGROUP_4`，4 位抢占优先级、0 位子优先级。构建时检查 `__NVIC_PRIO_BITS == 4`，运行时复核分组。中断优先级**数字越小越紧急**，与任务优先级方向相反。

| 对象 | 逻辑值 | 调用规则 |
|---|---|---|
| 内核调用边界 | 5 | `configMAX_SYSCALL_INTERRUPT_PRIORITY = 5U << (8U - __NVIC_PRIO_BITS)`，即 0x50。传给 HAL/CMSIS 的优先级仍用未移位值 5 |
| 外设中断 0～4 | 高于边界 | 不得调用任何 FreeRTOS API，包括 `FromISR`。首版不给普通业务外设使用 |
| 调用内核的外设中断 | 5～14 | 首轮建议 USART3 及其 DMA 为 6，SPI1 与 DMA 为 7，USART2 为 8，输入 EXTI 为 9。只用允许的 `…FromISR` 接口，在出口按唤醒结果执行 `portYIELD_FROM_ISR` |
| TIM6 | 14 | 只推进 HAL 时间，无任务通知。确认 HAL 重新初始化后仍为设计值 |
| PendSV、SysTick | 15 | 由端口设置为最低紧急度。SVC 按端口要求配置，不套用外设分档 |

逐个登记实际启用的 IRQ、回调链和 API，包括 HAL 回调间接调用。禁止让使用内核服务的中断保留默认优先级 0。中断只清标志、提交长度或索引并通知任务，不等待、不格式化日志、不做认证和写 Flash。

## 3. 任务与栈预算

表中优先级和栈深是首次构建的起点。按 [xTaskCreateStatic 的栈深定义](https://github.com/FreeRTOS/FreeRTOS-Kernel/blob/V11.3.3/include/task.h)，深度单位是 `StackType_t` 元素。目标端检查每个元素为 4 字节。

| 任务 | 优先级 | 栈深（字） | 唯一职责及等待方式 |
|---|---:|---:|---|
| Lock | 7 | 512 | 唯一调用 `lock_step` 和正常输出端口。按最早截止点限时等通知，禁止同步等待 TLS、存储或提示 |
| Health | 6 | 256 | 每 100 ms 抽样进度，唯一允许服务独立看门狗。只读固定大小健康快照 |
| Bus | 5 | 512 | SPI1 唯一事务调度者。驱动经 BSP 提交，等待请求或 DMA 结束，不占着总线轮询 Flash |
| Input | 4 | 512 | 矩阵键盘消抖和长短按、指纹串口和读卡状态机，按下一采样时间或输入通知唤醒 |
| Store | 4 | 768 | 配置、事件环和次数事务的唯一写入口。通过 Bus 分阶段完成并返回事务结果 |
| Net | 3 | 2048 | 独占 ESP、TLS 会话和协议收发。按字节预算分批处理，超载时限流或断开恢复 |
| Auth | 2 | 1024 | 执行耗时的凭据验证，返回带操作号和资格版本的结果，不能直接输出 |
| Audio | 2 | 512 | 中文 TTS 发送、超时与降级。旧语音包、I²S 与 DMA 补充方案停用，栈预算待测 |
| UI | 1 | 512 | 无屏模式反馈、非锁控状态灯提示、提示音及有界诊断输出，消费最新快照。禁止将指示灯显示当成执行器状态 |
| Idle | 0 | 256 | 内核空闲任务。不得在 Idle hook 中阻塞或喂狗 |

上表是目标配置。九个应用任务栈合计 6656 字，含 Idle 为 6912 字（27 KiB）。网络环和帧区另计 8 KiB，合计 35 KiB。TTS 发送缓冲、队列、TCB、MSP、TLS 和其他全局数据另核。依据 map 和实测栈水位去重，所有 DMA 区须可达，CCM 仅供 CPU 使用。

## 4. 消息传递与回锁时限

以下深度为初始值，实际内存按 `深度 × sizeof(元素)` 加控制结构计算。每个有界资源都要统计高水位、满次数和丢失原因。

| 通道 | 起始配置 | 满载规则 |
|---|---|---|
| Input、Net → Lock | 普通事件队列 16 项 | 新请求明确返回忙或本地提示，不覆盖旧项。撤销输出不经过此队列 |
| Auth、Store → Lock | 独立完成队列 8 项 | 发起每个需返回结果的步骤前预留一个完成位置，空间不足拒绝发起。每步只提交一次终态，超时后等取消确认或迟到结果再释放预留 |
| Lock → Auth、Store | 各 8 项 | 请求携带操作号、期限和缓冲引用。无法入队时不执行动作 |
| Input、Store → Bus | 8 项，分设备限额 | 每次完成释放片选，分段服务，避免一方长期占用。超时先停止相关 DMA 再归还缓冲 |
| Bus → Input、Store | 每个调用方最多 1 项在途，独立完成槽及通知 | 按请求号和代次确认，收到终态后再提交下一次。取消与 DMA 完成竞争时只归还一次缓冲 |
| Lock → Audio | 普通静态队列 4 项，锁定邮箱 1 项 | 零等待，锁定覆盖，过期丢弃，单向发送结果只作诊断，不报告播完 |
| Lock → UI | 长度 1 的状态快照 | 可覆盖旧快照，审计事件必须另走 Store |
| Lock → Net | 回复队列 8 项 | 接受远程请求前预留回复容量。回包受阻时停止接单，按 v6 保留去重结果，断连后禁止补发动作 |
| ISR → 所属任务 | 通知位与独立环形缓冲 | 通知可合并，实际数据按生产位置读取，不把通知次数当字节数 |

1. **单一等待点**。向 Lock 投递先成功入队，再以 `xTaskNotify(..., eSetBits)` 唤醒。Lock 用 `xTaskNotifyWait` 限时等待。通知只作提示，消费前检查实际队列。每轮先检查输出截止，再查完成队列，再处理有限个普通事件。仍有积压时不得因通知已清空而睡过工作。按批限制接入速率，超额时在生产端拒绝新请求。处理预算耗尽应有界退让，不能越过下一截止点。禁止高优先级任务无界自旋。
2. **独立截止点**。激活输出时仅登记一次 5 秒期限。使用无符号 tick 差计算已过时间，先判断是否到期，再计算剩余等待。每次唤醒和执行下一条消息前都检查到期，禁止收到消息就重新等待 5 秒。锁定、提示、录入各有独立起点。测试覆盖回绕，不依赖普通队列中的超时消息。
3. **异步裁决**。Lock 发起验证后可继续处理截止事件。Auth 返回时复核操作号、人员状态、版本、期限与取消标志。有扣次要求时等 Store 的已提交结果再复核一次。重连、旧回调、撤权和超时不能触发新的输出。
4. **所有权**。小消息按值传递，大块使用静态池的索引、长度和代次。发送成功转移所有权，失败由发送者回收。取消时由当前持有者确认停止后释放。禁止传栈地址，敏感缓冲用毕清除。队列、断言和诊断不得保留凭据原文。
5. **阻塞边界**。短临界区内不调用 HAL 阻塞函数和日志。耗时工作由所有者任务执行。确需共享互斥量时启用 `configUSE_MUTEXES` 并用静态互斥量，限定等待和锁序，禁止持锁等待另一任务的业务结果。即使有抢占，长时间关中断或挂起调度仍会拖延截止处理。

## 5. 启动、故障与交接

- 复位先将模拟输出设为无效，初始化 HAL、时钟和最小 BSP。此阶段保持业务 IRQ 关闭。先创建静态队列、缓冲池和所有任务，逐一核验句柄，再调用 `vTaskStartScheduler`。调度开始且接收者就绪后由所属任务启用业务 IRQ。启动期间拒绝普通动作，存储恢复、锁定校验和本地自检成功后才开放本地入口，网络另按 04 判定就绪。
- 调度器意外返回、对象创建失败、断言或栈溢出进入独立故障路径。只执行最小的输出无效化、记录故障码和受控恢复。不得依赖故障任务栈上的复杂处理、动态分配、排队日志和持续喂狗。实物输出未定义，软件调度成功不能代替硬件失效保护。
- 各任务的最长等待须有界，Lock 取业务截止和健康检查期限中较早的一项。Health 依据各任务声明的进度、合法阻塞原因和下次截止点判定健康。健康报告只由任务完成工作或主动确认空闲后刷新，ISR 活跃不代表任务有进展。正常断网可降级，关键任务失联停止喂狗。阈值以测得的最坏正常耗时和独立看门狗窗口校准。
- [T17～T20](13-联调验收与发布清单.md) 分别验证构建、时基与中断、调度时限、内存与故障。交付完整依赖版本、有效配置、向量归属、任务表、队列和栈水位、最坏延迟、故障恢复记录。**无板时只提交已完成的主机和交叉编译结果，实板列保留待验。**

> 变更：2026-12-23 将 FreeRTOS 定为目标板调度基线，验收见 T17～T20。

> 变更：2026-12-23 目标固件迁移到 Keil MDK（ARMCC 5），FreeRTOS 端口由 GCC ARM_CM4F 改为 RVDS ARM_CM4F。

> 2026-12-23 补充从寄存器自检程序切换至调度器的步骤。

> 变更：2026-12-24 Input 负责矩阵键盘和霍尔，UI 负责无屏提示，Audio 只发送。
