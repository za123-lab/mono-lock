#ifndef RTOS_ADMIN_H
#define RTOS_ADMIN_H

#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"
#include "lock_integ.h"

/*
 * 01 总集成 · RTOS 共享接线（仅 LOCK_INTEG 构建）：
 *   - 网络任务（Net）与管理会话层只通过本接口投递管理请求；请求由 Input 任务串行执行，
 *     不在 Net 任务直接进入 lock_integ。
 *   - 管理未授权 / 存储未就绪 / 写失败由 lock_integ 管理 API 返回负值，原样回传，不报成功。
 *   - 异步录卡/录指纹/删指纹：_begin 返回 0 仅表示受理；终态由 Input 轮询
 *     lock_integ_admin_status() 后以完成结果回报。
 *   - 接口约定见 _scratch/01-接口清单-20261226-R3.md。
 */

#define RTOS_ADMIN_REQ_DEPTH      4u
#define RTOS_ADMIN_UID_MAX        10u
#define RTOS_ADMIN_PIN_CHARS      6u

/* rtos_admin_submit() 返回值（仅表示入队结果，不是管理操作结果）。 */
#define RTOS_ADMIN_LINK_ERR_ARG   (-1)
#define RTOS_ADMIN_LINK_ERR_BUSY  (-2)

typedef struct
{
    uint32_t req_id;       /* 网络层操作号/请求号，原样回填 */
    uint32_t session_id;   /* 已认证管理会话标识（非 0） */
    uint8_t  op;           /* lock_integ_admin_op_t（1..6） */
    uint32_t user_id;      /* PIN_SET/USER_UNBIND/CARD_ENROLL/FP_ENROLL 使用 */
    uint32_t timeout_ms;   /* CARD_ENROLL/FP_ENROLL/FP_DELETE 使用；0=默认 30000 */
    uint16_t page;         /* FP_DELETE 使用 */
    uint8_t  uid[RTOS_ADMIN_UID_MAX]; /* CARD_REVOKE 使用 */
    uint8_t  uid_len;      /* CARD_REVOKE：4/7/10 */
    char     pin[RTOS_ADMIN_PIN_CHARS + 1u]; /* PIN_SET：6 位数字 + NUL */
} rtos_admin_req_t;

typedef struct
{
    uint32_t req_id;       /* 原操作号 */
    uint8_t  op;           /* lock_integ_admin_op_t */
    int32_t  rc;           /* 终态：0=成功；负值见错误映射 */
    uint16_t page;         /* FP_ENROLL/FP_DELETE 目标页；其他=LOCK_INTEG_ADMIN_PAGE_NONE */
} rtos_admin_result_t;

/* 观测计数（J-Link/串口/测试）。 */
extern volatile uint32_t g_rtos_admin_req_ok;
extern volatile uint32_t g_rtos_admin_req_reject;
extern volatile uint32_t g_rtos_admin_res_posted;
extern volatile uint32_t g_rtos_admin_res_drop;
extern volatile uint32_t g_rtos_admin_async_wait;

/* 调度器启动前创建静态队列；0=成功。由 rtos_app_start() 调用。 */
int rtos_admin_start(void);

/* 管理会话：鉴权成立后调用（绑定 lock_integ_bind_admin_guard）；0=成功。
 * op_mask 的 bit n 表示允许操作号 n（bit1..bit6）。 */
int rtos_admin_session_open(uint32_t session_id, uint32_t op_mask);
/* 退出/断连/超时/改密后关闭匹配会话并解绑守卫；session_id=0 强制关闭当前会话。 */
void rtos_admin_session_close(uint32_t session_id);

/* 网络任务投递一条管理请求到 Input 任务（非阻塞）。
 * 返回 0=已入队（不是执行成功）；RTOS_ADMIN_LINK_ERR_ARG/BUSY=未入队。 */
int rtos_admin_submit(const rtos_admin_req_t *req);

/* 完成通知：注册接收通知的任务句柄；每产生结果写完成队列并 Give 通知。 */
void rtos_admin_set_notify_task(TaskHandle_t task);
/* 非阻塞/阻塞取完成结果：1=取到，0=无/超时。 */
int rtos_admin_take_result(rtos_admin_result_t *out);
int rtos_admin_wait_result(rtos_admin_result_t *out, uint32_t timeout_ms);

/* Input 任务每拍（lock_integ_loop 之后）调用：串行执行请求/轮询异步终态。 */
void rtos_admin_input_poll(uint32_t now_ms);

/* 板端存储注入（Input 任务在 lock_integ 初始化前调用）：
 * 分区未确认时不注入、不读写 Flash，返回 LOCK_STORE_W25Q_ERR_UNCONFIRMED(-2)；
 * 成功则注入 lock_integ_set_access_store() 并返回 0。 */
int rtos_store_board_boot(void);
int rtos_store_board_ready(void);
int rtos_store_board_last_rc(void);
uint8_t rtos_store_partition_confirmed(void);

#endif /* RTOS_ADMIN_H */
