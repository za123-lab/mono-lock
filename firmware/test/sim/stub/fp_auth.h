#ifndef SIM_FP_AUTH_H
#define SIM_FP_AUTH_H

/*
 * SIM-1 主机替身：fp_auth.h
 * 真实 fp_auth 依赖 FPM10A 与 USART2；主机侧按 docs/27 §2.2「指纹先仅模拟模块返回值」，
 * 由命令注入 NONE/OK/FAIL 一次性结论，不替换 lock_auth 的失败计数裁决。
 */
#include <stdint.h>

#define FP_AUTH_NONE 0
#define FP_AUTH_OK   1
#define FP_AUTH_FAIL 2
#define FP_AUTH_PAGE_NONE 0xFFFFu

void fp_auth_init(void);
int fp_auth_poll_page(uint32_t now_ms, uint16_t *page_out);
int fp_auth_poll(uint32_t now_ms);

/* 与真实头文件同名的诊断计数（lock_integ 的 IS 状态行读取该值）。 */
extern volatile uint32_t g_fp_auth_capacity;

/* 主机替身：与真实 fp_auth.h 同签名的指纹管理接口（由 sim_core 实现模拟模块行为）。 */
#define FP_ADMIN_BUSY       0
#define FP_ADMIN_OK         1
#define FP_ADMIN_FAIL       2
#define FP_ADMIN_CANCELLED  3
#define FP_ADMIN_TIMEOUT    4
#define FP_ADMIN_ERR_ARG    (-1)
#define FP_ADMIN_ERR_BUSY   (-2)
#define FP_ADMIN_BITS_MAX   125u

int fp_auth_admin_active(void);
uint8_t fp_auth_admin_stage(void);
void fp_auth_admin_cancel(void);
int fp_auth_admin_enroll_begin(const uint8_t *occupied_bits, uint16_t bits_len,
                               uint32_t now_ms, uint32_t timeout_ms);
int fp_auth_admin_enroll_poll(uint32_t now_ms, uint16_t *page_out);
int fp_auth_admin_delete_begin(uint16_t page, uint32_t now_ms, uint32_t timeout_ms);
int fp_auth_admin_delete_poll(uint32_t now_ms);

#endif /* SIM_FP_AUTH_H */
