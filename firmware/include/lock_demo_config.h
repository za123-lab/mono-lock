#ifndef LOCK_DEMO_CONFIG_H
#define LOCK_DEMO_CONFIG_H

#include "lock_cred.h"

/*
 * 演示初始凭据配置（纯 C，无 HAL / RTOS / 动态分配）。
 *
 * 把原本硬编码在 lock_cred.c 的「固定 PIN + 已登记卡」隔离到本模块，作为整机演示的
 * 出厂初始配置。02 组接入动态凭据后，通过 lock_cred_set_table() 注入运行时表覆盖演示值；
 * 未注入时 lock_cred 回落到这里。演示数据不参与「人员权限」判定，只作凭据本体比对。
 *
 * 修改 / 批量维护见 lock_demo_config.c 顶部注释。
 */
void lock_demo_config_load(lock_cred_table_t *t);

#endif /* LOCK_DEMO_CONFIG_H */
