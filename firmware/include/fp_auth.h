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

/*
 * 指纹管理（双采录入一枚模板 / 删除指定页模板），供 01 lock_integ 管理入口调用。
 * 与认证共用 USART2 与 FPM10A 协议核；管理操作进行期间 fp_auth_poll_page 返回 NONE，
 * 不发起认证、不把管理过程误报为认证结论。非阻塞轮询，须在任务上下文调用。
 *
 * 录入流程（双采）：读容量 → 读索引并校验 → 选“模块空闲且 02 未占用”的最小页
 *   → GenImg/Img2Tz1 → 抬指（连续两次无手指）→ GenImg/Img2Tz2 → RegModel
 *   → Store 指定页 → 只读回读索引确认该页已占用。任一步失败/取消/超时均返回失败，
 *   只有写后核对通过才返回 FP_ADMIN_OK。
 * 删除流程：读容量 → 读索引确认目标页已占用 → Delete 指定页 → 回读索引确认已释放。
 *   Delete 未收到成功应答或回读仍占用时绝不报成功。
 * 页面选择由调用方提供 02 已占用位图（每字节 8 页，bit=1 表示 02 已有记录），
 *   模块侧占用以本次 ReadConList 校验结果为准，不覆盖既有模板。
 */
#define FP_ADMIN_BUSY       0
#define FP_ADMIN_OK         1
#define FP_ADMIN_FAIL       2
#define FP_ADMIN_CANCELLED  3
#define FP_ADMIN_TIMEOUT    4

#define FP_ADMIN_ERR_ARG    (-1)
#define FP_ADMIN_ERR_BUSY   (-2)
#define FP_ADMIN_BITS_MAX   125u /* ceil(1000/8) */

/* 管理状态：1=管理操作占用中（含等待上层取走终态）；0=空闲。 */
int fp_auth_admin_active(void);
/* 当前阶段码（仅提示用，不参与裁决）：0=空闲 1=读容量 2=读索引 3=采集1 4=抬指 5=采集2
 * 6=合并 7=保存 8=写后核对 9=删除 10=删后核对。 */
uint8_t fp_auth_admin_stage(void);
/* 请求取消当前管理操作；下一次 poll 返回 FP_ADMIN_CANCELLED，不报成功。 */
void fp_auth_admin_cancel(void);

/* 开始双采录入。occupied_bits/bits_len 为 02 已占用页位图（长度 1..125；NULL/0 视为无记录）。
 * 成功返回 0；忙碌返回 FP_ADMIN_ERR_BUSY；参数非法返回 FP_ADMIN_ERR_ARG。 */
int fp_auth_admin_enroll_begin(const uint8_t *occupied_bits, uint16_t bits_len,
                               uint32_t now_ms, uint32_t timeout_ms);
/* 轮询录入：返回 FP_ADMIN_BUSY/OK/FAIL/CANCELLED/TIMEOUT；OK 时 *page_out 写入新模板页号。 */
int fp_auth_admin_enroll_poll(uint32_t now_ms, uint16_t *page_out);

/* 开始删除指定页模板（不删除其他页）。成功返回 0；忙碌/参数非法返回负值。 */
int fp_auth_admin_delete_begin(uint16_t page, uint32_t now_ms, uint32_t timeout_ms);
/* 轮询删除：返回 FP_ADMIN_BUSY/OK/FAIL/CANCELLED/TIMEOUT。 */
int fp_auth_admin_delete_poll(uint32_t now_ms);

#endif /* FP_AUTH_H */
