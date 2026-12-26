#ifndef LOCK_INTEG_H
#define LOCK_INTEG_H

#include <stdint.h>
#include "lock_auth.h"
#include "hall_sensor.h"

/*
 * P0 离线电子锁整机集成编排（仅 -ExtraDefines LOCK_INTEG 构建；默认构建不引用、不配置外接引脚）。
 *
 * 作用：在 Input 任务每 10 ms 周期里，把三种认证方式接到同一个统一认证/开锁状态机上：
 *   - 矩阵键盘 PIN：bsp_keypad_scan → keypad_matrix → key_input → lock_cred_pin_match；
 *   - 指纹：fp_auth_poll（FPM10A 采集+搜索）→ 命中即合法；
 *   - RFID：Bus 任务读卡（rc522）→ rfid_card 去抖 → lock_cred_card_match。
 * 认证成功经 lock_auth 触发一次开锁：调用 rtos_app_notify_unlock() 让 Lock 任务点亮 LED1，
 * 5 s 后由 Lock 任务自动回锁（docs/04 §4.1、docs/01 F4）。失败/锁定由本层驱动 RGB/蜂鸣/语音。
 * 霍尔门态（hall_sensor）仅提示，不参与授权。所有串口报告行不含 PIN/完整卡号。
 *
 * 边界：外接引脚（键盘/指纹/RC522）在 docs/03 仍为草案，本镜像仅用于课程整机演示，默认构建不启用。
 */
void lock_integ_loop(uint32_t loopn, uint32_t now_ms);

/* J-Link / 串口诊断可观测计数。 */
extern volatile uint32_t g_integ_inited;   /* 1=外设已初始化 */
extern volatile uint32_t g_integ_attempts; /* 认证尝试次数 */
extern volatile uint32_t g_integ_ok;       /* 成功开锁次数 */
extern volatile uint32_t g_integ_deny;     /* 拒绝次数（含锁定期） */

/*
 * 主机模拟器只读快照（仅 LOCK_INTEG 构建链接；板端不使用）。
 * 把内部静态 s_auth / s_hall 拷出，供 SIM-1 输出 authState/failCount/door，
 * 不改变任何裁决逻辑与状态。auth_out/hall_out 允许为 NULL。
 */
void lock_integ_debug_snapshot(lock_auth_t *auth_out, hall_sensor_t *hall_out);

/*
 * 最近一次指纹命中的库内页号（0..999）；无命中或未初始化时为 FP_AUTH_PAGE_NONE。
 * 供上层按指纹页号查询人员权限，或供主机模拟器只读观测（不改变任何裁决逻辑）。
 */
uint16_t lock_integ_last_finger_page(void);

/* 最近一次认证归属人员（02 lock_access 按卡/指纹页查询；0=未绑定）。只读观测。 */
uint32_t lock_integ_last_person(void);
/* 05 事件窗口当前保留条数（观测用，验证认证事件已记录）。 */
uint32_t lock_integ_event_count(void);
/* 注入 02 lock_access 存储后端（SIM/未来板端持久化）；须在 lock_integ_loop 初始化前调用。 */
struct lock_access_store;
void lock_integ_set_access_store(const struct lock_access_store *store);

#endif /* LOCK_INTEG_H */
