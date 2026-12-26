#ifndef LOCK_INTEG_H
#define LOCK_INTEG_H

#include <stdint.h>
#include "lock_auth.h"
#include "hall_sensor.h"
#include "lock_pin_policy.h"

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
extern volatile uint32_t g_integ_ev_err;   /* 05 事件窗口写入失败累计次数（每次写失败另出 EVW 串口行） */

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
#include "lock_event_window.h"

/* 05 事件窗口当前保留条数（观测用，验证认证事件已记录）。 */
uint32_t lock_integ_event_count(void);
/* 05 事件窗口中指定结果（LOCK_EVENT_RESULT_OK / DENY）的条数，只读。 */
uint32_t lock_integ_event_result_count(uint8_t result);
/* 05 事件窗口只读按索引读取（0..event_count-1），返回 0 成功；供 05 回放/对账。 */
int lock_integ_event_peek_at(uint32_t index, lock_event_t *out);
/* 注入 02 lock_access 存储后端（SIM/未来板端持久化）；须在 lock_integ_loop 初始化前调用。 */
struct lock_access_store;
void lock_integ_set_access_store(const struct lock_access_store *store);

/*
 * ---- 01 业务接入整改（2026-12-26，R2 契约）----
 *
 * 权限单一事实来源：卡=lock_access_card_authorize；指纹=lock_access_fp_lookup 存在性；
 * 普通 PIN=02 verifier + 03 策略；PIN SUBMIT 在持久化就绪时经 lock_pin_bridge_authenticate
 * （只认 granted，store_error 拒绝且不计密码失败），否则按演示路径直接裁决普通 PIN、
 * 临时码一律失败关闭。存储/策略失败输出脱敏行 `SE m=<P|T> store=1`；告警事件只经
 * `AL ev=<标签>` 输出（不写入 05 认证事件窗口）。
 */

/* 绑定临时码签发所需随机源（NULL 或 fill==NULL 清除绑定→ temp_add 拒绝）。
 * 初始化前后调用均可；初始化时自动重新应用已绑定项。板端硬件 RNG 未核前保持未绑定。 */
void lock_integ_bind_random(const lock_pin_random_if_t *random);
/* 注入可信时间（Unix 秒 + trusted；unix_sec=0 或 trusted=0 时拒绝临时码，普通码不受影响）。 */
void lock_integ_set_clock(uint32_t unix_sec, uint8_t trusted);
/* 注入可信本地时分（供 04 勿扰判定；time_known=0 按日间；不改变认证时间契约）。 */
void lock_integ_set_local_time(uint8_t time_known, uint8_t hour, uint8_t minute);
/* 勿扰模式：0=OFF/1=ON/2=AUTO（默认 AUTO，[22:00,07:00) 静音普通声音）。 */
void lock_integ_set_dnd(uint8_t mode);

/*
 * 临时码管理（仅本机维护/主机测试，不进按键轮询路径；需持久化就绪）：
 * 返回 0=成功；>0=03 lock_pin_temp_status_t 业务错误；<0=lock_access_rc_t 存储/状态错误。
 * 默认 NULL store 演示路径禁止签发（返回 -5 LOCK_ACCESS_ERR_STORE）。
 */
int lock_integ_temp_add(const char *pin6, uint32_t expire_sec, uint16_t max_uses,
                        char *ref_out, uint32_t ref_cap);
int lock_integ_temp_del(const char *ref);
int lock_integ_set_peek(int enabled);
int lock_integ_get_peek(void);
uint32_t lock_integ_temp_count(void);

/* 撤销卡/指纹页凭据（管理员在线由入口临时置位，成功后落盘；落盘失败回滚并返回错误）。 */
int lock_integ_card_remove_uid(const uint8_t *uid, uint8_t uid_len);
/* 维护/测试登记：指定 userId 建人员与按 UID（4/7/10 字节）绑卡，落盘失败回滚内存新增。 */
int lock_integ_user_add_with_id(uint32_t user_id, const char *name);
int lock_integ_card_add_uid(const uint8_t *uid, uint8_t uid_len, uint32_t user_id);
int lock_integ_fp_remove_page(uint16_t page);

/* 只读观测。 */
int lock_integ_store_ready(void);    /* 1=02 初始化成功且读写回调齐全 */
int lock_integ_pin_load_failed(void);/* 1=02/03 策略装载失败（PIN 失败关闭） */
int lock_integ_random_bound(void);   /* 1=已显式绑定随机源 */

#endif /* LOCK_INTEG_H */
