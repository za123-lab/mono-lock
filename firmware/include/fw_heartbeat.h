#ifndef FW_HEARTBEAT_H
#define FW_HEARTBEAT_H

#include <stddef.h>
#include <stdint.h>

/*
 * 串口心跳帧格式化（纯 C：无 HAL / RTOS / stdio / snprintf，适配 Keil microlib）。
 *
 * 输出固定为一行 ASCII（字段顺序与 docs/17 P0-2 一致，形如）：
 *   HB hal=<u32> kern=<u32> lock=<u32> fw=<u32> health=<u32> qok=<u32> qfail=<u32>
 *      qrecv=<u32> oacc=<u32> oapp=<u32> orev=<u32> odup=<u32> uwake=<u32> utmo=<u32>
 *      isrrx=<u32> isrtx=<u32> hbok=<u32> hbdone=<u32> hbskip=<u32> hbfail=<u32>
 *      latmax=<u32>\r\n
 *   （实际为一整行，字段之间单空格，无换行折行；<u32> 为无符号十进制，最多 10 位。）
 *
 * 字段来源（由调用方填入 snapshot，本模块不读全局）：
 *   hal=g_hal_tick_snapshot, kern=g_kernel_tick_snapshot, lock=g_lock_cycle,
 *   fw=g_fw_heartbeat, health=g_health_count, qok=g_q_sent_ok, qfail=g_q_sent_fail,
 *   qrecv=g_q_recv, oacc=g_out_accepted, oapp=g_out_applied, orev=g_out_revoked,
 *   odup=g_out_dup_ignored, uwake=g_uart_wake_count, utmo=g_uart_timeout_count,
 *   isrrx=g_uart_isr_rx_count, isrtx=g_uart_isr_tx_count, hbok=g_hb_tx_accepted,
 *   hbdone=g_hb_tx_done, hbskip=g_hb_tx_skipped, hbfail=g_hb_tx_failed,
 *   latmax=g_uart_wake_latency_max（字段名与 21 字段布局不变；值为 DWT 周期数，不再是 1ms tick 差）。
 *
 * fw_heartbeat_format() 约定：
 *   - 返回“所需长度”（不含结尾 NUL），与 cap 是否足够无关；截断时也如实返回完整长度。
 *   - cap > 0 且 buf != NULL 时始终写入 NUL 结尾；最多写 cap 字节，绝不越界。
 *   - cap == 0 或 buf == NULL 时不写任何字节（仍返回所需长度）。
 *   - s == NULL 视为错误输入：返回 0；cap > 0 且 buf != NULL 时写入空串。
 *   - 缓冲与快照由调用方提供；本函数不使用静态/全局可变状态，可重入（不同 buf）。
 *
 * FW_HEARTBEAT_LINE_MAX = 384：按 21 个字段均取 UINT32_MAX（10 位）估算，
 * 最坏所需长度 3("HB ") + 95(字段名) + 21('=') + 210(数字) + 20(空格) + 2("\r\n") = 351，
 * 再加 1 字节 NUL 共 352 < 384；上界由 fw_heartbeat.c 的编译期静态断言并测试核验。
 */
#define FW_HEARTBEAT_LINE_MAX 384U

typedef struct
{
    uint32_t hal;
    uint32_t kern;
    uint32_t lock;
    uint32_t fw;
    uint32_t health;
    uint32_t qok;
    uint32_t qfail;
    uint32_t qrecv;
    uint32_t oacc;
    uint32_t oapp;
    uint32_t orev;
    uint32_t odup;
    uint32_t uwake;
    uint32_t utmo;
    uint32_t isrrx;
    uint32_t isrtx;
    uint32_t hbok;
    uint32_t hbdone;
    uint32_t hbskip;
    uint32_t hbfail;
    uint32_t latmax;
} fw_heartbeat_snapshot_t;

size_t fw_heartbeat_format(char *buf, size_t cap, const fw_heartbeat_snapshot_t *s);

#endif /* FW_HEARTBEAT_H */
