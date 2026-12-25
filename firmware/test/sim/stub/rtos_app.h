#ifndef SIM_RTOS_APP_H
#define SIM_RTOS_APP_H

/*
 * SIM-1 主机替身：rtos_app.h
 * lock_integ 只在认证成功时调用 rtos_app_notify_unlock()（真实板端推入队列通知 Lock 任务）。
 * 主机侧改为记账一次开锁通知，不作为锁舌到位、不直接写 unlock=true。
 */
#include <stdint.h>

/* 记录一次“开锁通知”（相当于通知 Lock 任务执行模拟开锁）。返回 1=已受理。 */
int rtos_app_notify_unlock(uint32_t src);

#endif /* SIM_RTOS_APP_H */
