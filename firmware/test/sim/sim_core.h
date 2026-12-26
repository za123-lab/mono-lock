#ifndef SIM_CORE_H
#define SIM_CORE_H

/*
 * SIM-1 固件命令行模拟器核心（主机侧，WSL Ubuntu gcc）。
 *
 * 复用真实固件编排 lock_integ.c 与全部纯 C 裁决模块（lock_auth / lock_cred /
 * key_input / keypad_matrix / rfid_card / hall_sensor / rgb_indicator / beep_timer /
 * tts_catalog）。仅用替身头文件替换 BSP 采样、总线读卡、指纹查询、RTOS 通知、
 * 串口与灯声输出；时钟由本引擎按 10 ms 步进注入。
 *
 * 输出约定（docs/27 §2.4）：标准输出每行一条 JSON；诊断另走 stderr。
 * JSON 至少包含 seq/nowMs/authState/failCount/unlockCount/door/beep/rgb/source。
 */
#include <stdint.h>

typedef struct
{
    uint32_t seq;            /* 已完成输出的 JSON 行序号（从 1 起） */
    uint32_t now_ms;         /* 模拟毫秒时基 */
    uint32_t auth_state;     /* lock_auth_state_t 0..3 */
    uint32_t fail_count;     /* 连续失败次数 */
    uint32_t unlock_notify;  /* 真实开锁通知次数（rtos_app_notify_unlock 计数） */
    uint32_t attempts;       /* g_integ_attempts */
    uint32_t deny;           /* g_integ_deny */
    uint32_t ok;             /* g_integ_ok */
    uint32_t deadline_ms;    /* 当前状态截止时刻 */
    int door;                /* -1=未知 0=开门 1=关门（near=开，far=关） */
    int beep_on;             /* 1=蜂鸣中 */
    uint8_t rgb_bits;        /* 当前逻辑颜色位 bit0=R,bit1=G,bit2=B */
    int last_voice;          /* 最近一次 TTS 提示编号，-1=无 */
    int last_fp_page;        /* 最近一次指纹命中页号，-1=无（供按页号查询权限演示） */
} sim_snapshot_t;

/* 重置引擎并推进到 READY（约 200 ms，完成 lock_integ 初始化）。 */
void sim_reset(void);
/* 冷重启：保留内存模拟持久化快照，仅重置运行时并重新初始化（验证重启恢复）。 */
void sim_reboot(void);

/* 主机内存存储后端控制（仅 SIM；默认启用并随 sim_reset 清空为首次启动）。 */
void sim_store_set_enabled(int enabled); /* 0=注入 NULL store（演示路径） */
void sim_fail_unlock_notify(int fail);   /* 1=模拟 rtos_app_notify_unlock 队列满/未就绪（返回 0） */
void sim_store_fail_writes(int fail);    /* 1=模拟持久化写入失败 */
void sim_store_corrupt(void);            /* 注入损坏快照（验证装载失败 fail-closed） */

/* 逐 10 ms 推进模拟时间，保留不足一轮的余数；跨过中间事件逐个记录。 */
void sim_advance_ms(uint32_t ms);

uint32_t sim_now_ms(void);
void sim_snapshot(sim_snapshot_t *out);

/* 打印当前快照为一行 JSON（event 字段标 "status"）。 */
void sim_print_status(void);

/* 冲刷本轮事件队列（每个事件一行 JSON）。 */
void sim_flush_events(void);

/* ---- 输入注入 ---- */
void sim_set_key_mask(uint16_t mask);
void sim_press_key(char token);       /* 设置某键按下（掩码） */
void sim_release_all(void);
void sim_type_digits(const char *digits); /* 逐数字键按下+释放，每键约 80 ms */
void sim_press_hash(void);
void sim_card_present(const uint8_t *uid, uint8_t len);
void sim_card_remove(void);
void sim_finger(int result);          /* FP_AUTH_OK/FAIL/NONE 一次性待取结论 */
void sim_finger_page(int result, uint16_t page); /* 同上，并指定命中页号（FP_AUTH_OK 时生效） */
void sim_door_raw(uint8_t raw);       /* 0=near(开门) 1=far(关门) */

/* 日志包含性检查（用于断言日志不含 PIN 明文）。 */
int sim_uart_log_contains(const char *needle);

/* ---- 只读观测（供 05 事件回放联调与对账；不改变任何裁决逻辑） ---- */
/* 已受理的开锁通知次数（rtos_app_notify_unlock 返回 1 的累计）。 */
uint32_t sim_unlock_notify_count(void);
/* 当前是否处于锁定（lock_auth 连续失败 5 次后 60 s 锁定）。 */
int sim_auth_locked_out(void);

/* ---- v0.3.x/L2 管理入口主机替身控制（仅 SIM；整机默认不绑定守卫）---- */
/* 绑定/解绑替身会话守卫：session_id 必须等于给定值且操作位在 op_mask 内（bit op）。 */
void sim_admin_bind_stub(uint32_t session_id);
void sim_admin_bind_stub_mask(uint32_t session_id, uint32_t op_mask);
void sim_admin_unbind(void);
/* 模拟指纹模块模板占用表（跨 sim_reboot 保留；sim_reset 重置为仅演示页 0 占用）。 */
void sim_fp_module_set_used(uint16_t page, int used);
int  sim_fp_module_is_used(uint16_t page);
/* 模拟管理模块终态：mode 0=成功 1=失败；delay 完成前耗时（0=下一次 poll 完成）。 */
void sim_fp_admin_set_mode(int mode);
void sim_fp_admin_set_delay(uint32_t ms);

#endif /* SIM_CORE_H */
