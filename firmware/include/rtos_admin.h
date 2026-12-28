#ifndef RTOS_ADMIN_H
#define RTOS_ADMIN_H

#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"
#include "lock_integ.h"
#include "lock_pin_limits.h"

/*
 * 01 总集成 · RTOS 共享接线（仅 LOCK_INTEG 构建）：
 *   - 网络任务（Net）与管理会话层只通过本接口投递管理请求；请求由 Input 任务串行执行，
 *     不在 Net 任务直接进入 lock_integ。
 *   - 管理未授权 / 存储未就绪 / 写失败由 lock_integ 管理 API 返回负值，原样回传，不报成功。
 *   - 异步录卡/录指纹/删指纹：_begin 返回 0 先发 kind=ACCEPTED（WAIT）；终态由 Input
 *     轮询 lock_integ_admin_status()（active 1→0）后以 kind=FINAL + last_rc/last_page 回报。
 *   - 管理操作号 1..14（1..7 见上；8..14 为 MODE PEEK 查询/设置与 TEMPPW ADD/LIST/详情/DEL/CLR，
 *     见 docs/43 §3 与本头字段）。
 *   - 接口约定见 docs/38 §2.2 与本头文件（原 _scratch/01-接口清单-20261226-R3.md）。
 */

#define RTOS_ADMIN_REQ_DEPTH      4u
#define RTOS_ADMIN_UID_MAX        10u
#define RTOS_ADMIN_PIN_CHARS      LOCK_PIN_MAX_LEN
#define RTOS_ADMIN_TEMP_REF_CAP   (LOCK_PIN_POLICY_REF_CHARS + 1u) /* 't' + 16 位十六进制 + NUL */
#define RTOS_ADMIN_NAME_MAX       96u /* docs/04 §3.1 姓名 UTF-8 字节上限（24 码点最宽 96 B） */
#define RTOS_ADMIN_NAME_CAP       (RTOS_ADMIN_NAME_MAX + 1u)
/* bit n = 允许操作号 n；bit1..bit14 = PIN_SET/USER_UNBIND/CARD_ENROLL/CARD_REVOKE/FP_ENROLL/
 * FP_DELETE/REMOTE_UNLOCK（1..7）+ MODE_PEEK_GET/MODE_PEEK_SET/TEMP_ADD/TEMP_LIST/TEMP_GET/
 * TEMP_DEL/TEMP_CLR（8..14，docs/43 §3）+ PASSWORD_SET（15）+ v0.6.0 人员管理
 * USER_ADD..PINBIND（16..25，docs/04 §3.1）。限有效位，禁止直接开放全部位。 */
#define RTOS_ADMIN_OP_MASK_ALL    0x03FFFFFEu

/* rtos_admin_submit() 返回值（仅表示入队结果，不是管理操作结果）。 */
#define RTOS_ADMIN_LINK_ERR_ARG   (-1)
#define RTOS_ADMIN_LINK_ERR_BUSY  (-2)

/* 结果类别：异步 _begin 受理(WAIT)与终态分离，均复用同一完成队列/通知。 */
#define RTOS_ADMIN_RES_FINAL      0u /* 同步执行结果或异步终态（先看 rc/page） */
#define RTOS_ADMIN_RES_ACCEPTED   1u /* 异步 _begin 已受理（WAIT）；rc=0，终态随后另发 FINAL */

typedef struct
{
    uint32_t req_id;       /* 网络层操作号/请求号，原样回填 */
    uint32_t session_id;   /* 已认证管理会话标识（非 0） */
    uint8_t  op;           /* lock_integ_admin_op_t（1..14） */
    uint32_t user_id;      /* PIN_SET/USER_UNBIND/CARD_ENROLL/FP_ENROLL 使用 */
    uint32_t timeout_ms;   /* CARD_ENROLL/FP_ENROLL/FP_DELETE 使用；0=默认 30000 */
    uint16_t page;         /* FP_DELETE 使用 */
    uint8_t  uid[RTOS_ADMIN_UID_MAX]; /* CARD_REVOKE 使用 */
    uint8_t  uid_len;      /* CARD_REVOKE：4/7/10 */
    char     pin[RTOS_ADMIN_PIN_CHARS + 1u]; /* PIN_SET / TEMP_ADD：6～12 位数字 + NUL */
    /* TEMPPW / MODE 管理补充字段（未用字段由调用方清零，处理方按 op 忽略）。 */
    uint32_t expire_sec;   /* TEMP_ADD：过期 Unix 秒 */
    uint16_t max_uses;     /* TEMP_ADD：0=不限，1..255 */
    uint8_t  index;        /* TEMP_GET：0..31 */
    uint8_t  flag;         /* MODE_PEEK_SET：0=关闭，1=开启 */
    char     ref[RTOS_ADMIN_TEMP_REF_CAP]; /* TEMP_DEL：'t' + 16 位十六进制 */
    /* PASSWORD_SET（op15 改密）：新管理员摘要（非明文），由 lock_integ 串行落盘。 */
    uint8_t  salt[16];
    uint8_t  salt_len;
    uint8_t  hash[32];
    uint8_t  hash_len;
    uint32_t iterations;
    /* v0.6.0 人员管理（op16..25）：User NEXT 游标与人员姓名（≤96 字节 UTF-8 + NUL）。 */
    uint32_t after_user_id;   /* USER_NEXT：0=从头 */
    char     name[RTOS_ADMIN_NAME_CAP]; /* USER_ADD / USER_RENAME */
} rtos_admin_req_t;

typedef struct
{
    uint32_t req_id;       /* 原操作号 */
    uint8_t  op;           /* lock_integ_admin_op_t */
    int32_t  rc;           /* 终态：0=成功；负值见错误映射；ACCEPTED 时 rc=0 */
    uint16_t page;         /* FP_ENROLL/FP_DELETE 目标页；其他=LOCK_INTEG_ADMIN_PAGE_NONE */
    uint8_t  kind;         /* RTOS_ADMIN_RES_FINAL / RTOS_ADMIN_RES_ACCEPTED */
    uint8_t  uid[RTOS_ADMIN_UID_MAX]; /* CARD_ENROLL FINAL 成功时的真实 UID；其他/失败 uid_len=0 */
    uint8_t  uid_len;      /* 0 或 4/7/10 */
    /* TEMPPW / MODE 查询类结果（写操作或无数据时保持 0，处理方按 op 忽略）。 */
    uint16_t count;        /* TEMP_LIST：有效项数量 */
    uint8_t  flag;         /* MODE_PEEK_GET：0=关闭，1=开启 */
    uint32_t expire_sec;   /* TEMP_GET：过期 Unix 秒 */
    uint16_t max_uses;     /* TEMP_GET：0=不限 */
    uint8_t  left;         /* TEMP_GET：剩余次数（0=不限或已耗尽） */
    char     ref[RTOS_ADMIN_TEMP_REF_CAP]; /* TEMP_GET：ref（脱敏，仅引用） */
    /* v0.6.0 人员管理查询结果（写操作或无数据时保持 0/空）。 */
    uint32_t user_id;      /* USER_NEXT：找到的编号（0=末尾无后继） */
    uint8_t  found;        /* USER_NEXT：1=找到 */
    uint8_t  enabled;      /* USER_NEXT：0=停用，1=启用 */
    char     name[RTOS_ADMIN_NAME_CAP]; /* USER_GET / USER_NEXT：姓名 */
} rtos_admin_result_t;

/* 观测计数（J-Link/串口/测试）。 */
extern volatile uint32_t g_rtos_admin_req_ok;
extern volatile uint32_t g_rtos_admin_req_reject;
extern volatile uint32_t g_rtos_admin_res_posted;
extern volatile uint32_t g_rtos_admin_res_drop;
extern volatile uint32_t g_rtos_admin_async_wait;
extern volatile uint32_t g_rtos_admin_async_accept;
extern volatile uint32_t g_rtos_admin_cancel_req;

/* 调度器启动前创建静态队列；0=成功。由 rtos_app_start() 调用。 */
int rtos_admin_start(void);

/* 管理会话：鉴权成立后调用（绑定 lock_integ_bind_admin_guard）；0=成功。
 * op_mask 的 bit n 表示允许操作号 n（bit1..bit14，见 RTOS_ADMIN_OP_MASK_ALL）。 */
int rtos_admin_session_open(uint32_t session_id, uint32_t op_mask);
/* AUTH 成功入口：等价 session_open(session_id, RTOS_ADMIN_OP_MASK_ALL)（op 1..14）；0=成功。 */
int rtos_admin_auth_open(uint32_t session_id);
/* 退出/断连/超时/改密后关闭匹配会话并解绑守卫；session_id=0 强制关闭当前会话。
 * 同时置位“取消待处理”，由 Input 任务在下一次 rtos_admin_input_poll() 中调用
 * lock_integ_admin_cancel()（绝不在本调用者/Net 任务直接进入 lock_integ 静态状态）。 */
void rtos_admin_session_close(uint32_t session_id);

/* 设备真实返回码 rc → docs/04 协议码（docs/38 §4.2）；op 用于 -2/-3 的卡/指纹/用户区分，
 * 以及区分 MODE/TEMPPW 的 TEMP_FULL(12)/CONFLICT(10)/NOT_FOUND(4) 语义。
 * rc 可为负值（lock_access_rc_t / LOCK_INTEG_ADMIN_ERR_*）或正值（lock_pin_temp_status_t 1..9）。
 * 返回 0=成功；失败返回 1/2/3/4/5/7/8/9/10/12/13/14。未列出的错误按 1(BUSY) 处理，绝不返回成功。 */
int rtos_admin_rc_to_code(uint8_t op, int32_t rc);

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
