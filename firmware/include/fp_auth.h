#ifndef FP_AUTH_H
#define FP_AUTH_H

#include <stdint.h>

/*
 * 指纹认证驱动器（仅 LOCK_INTEG 整机集成构建编译；默认构建为空翻译单元）。
 *
 * 目标：把 FPM10A 的「读参数 → 采集 → 生成特征 → 库内搜索」封装成一个非阻塞、可每 10 ms
 * 轮询的状态机，供 Input 任务的集成循环调用。复用 bsp_usart2（USART2/PA2/PA3, 57600 8N1）
 * 与 fpm10a 协议核；不写任何指纹模板，只做匹配（录入/删除属 P1）。
 *
 * 结论语义：
 *   FP_AUTH_NONE：无结论（冷却中 / 未按手指 / 处理中 / 通信重试）。
 *   FP_AUTH_OK  ：采集到指纹且库内搜索命中（合法凭据）。
 *   FP_AUTH_FAIL：采集到指纹但库内无匹配 / 不匹配（明确拒绝，计入一次失败）。
 *   仅「采到图后搜索返回未匹配」才报 FAIL；无手指与通信超时只静默重试，不算失败。
 *
 * 同一次按住只返回一次结论，连续两次明确无手指后重新接受按压。
 * 调用约定：任务上下文每 tick 调用 fp_auth_poll()；内部单命令在途，绝不在等应答时阻塞。
 */

#define FP_AUTH_NONE 0
#define FP_AUTH_OK   1
#define FP_AUTH_FAIL 2

/*
 * 指纹命中页号：FP_AUTH_OK 时有效（0..999，对应 FPM10A 库内页号，见 docs/04 §2 page）；
 * FP_AUTH_FAIL/FP_AUTH_NONE 时无意义，统一用此哨兵值，便于上层「未取得页号只展示模块识别、
 * 不声称已验证人员权限」（docs/27 §3）。
 */
#define FP_AUTH_PAGE_NONE 0xFFFFu

void fp_auth_init(void);

/*
 * 轮询指纹认证，返回 FP_AUTH_NONE/OK/FAIL（语义见上）。
 * 当返回 FP_AUTH_OK 且 page_out 非空时，*page_out 写入本次命中的指纹库页号（0..999），
 * 供上层按页号查询人员权限、并在 UNLOCK 事件中携带 F,page。其余结论不写有效页号。
 * page_out 可为 NULL（等价只取结论）。单任务上下文每 tick 调用，非阻塞。
 */
int fp_auth_poll_page(uint32_t now_ms, uint16_t *page_out);

/* 兼容旧调用：等价于 fp_auth_poll_page(now_ms, NULL)。 */
int fp_auth_poll(uint32_t now_ms);

/* J-Link / 串口诊断可观测计数。 */
extern volatile uint32_t g_fp_auth_starts;   /* 已发起认证轮次数 */
extern volatile uint32_t g_fp_auth_ok;       /* 匹配成功次数 */
extern volatile uint32_t g_fp_auth_fail;     /* 明确不匹配次数 */
extern volatile uint32_t g_fp_auth_retries;  /* GenImg/超时重试次数 */
extern volatile uint32_t g_fp_auth_capacity; /* 最近读到的模块容量 */

#endif /* FP_AUTH_H */
