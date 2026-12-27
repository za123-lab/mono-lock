#ifdef LOCK_INTEG
/*
 * 01 总集成 · RTOS 共享接线（仅 LOCK_INTEG 构建）。
 *
 * 请求路径：Net 任务 rtos_admin_submit() → 静态请求队列 → Input 任务
 * rtos_admin_input_poll() 每拍取一条串行调用 lock_integ_admin_*（与认证/录入共用同一
 * Input 上下文，避免并发访问 lock_integ 静态状态）。
 * 完成路径：Input 写静态完成队列并 xTaskNotifyGive(Net)；Net 用 take/wait 取结果。
 * 异步录入/删除：_begin 返回 0 只登记 pending，不产生完成结果；Input 每拍查
 * lock_integ_admin_status()，active 由 1→0 才按 last_rc/last_page 回报终态。
 * 队列深度与 inflight 计数保证每笔已受理请求都预留一个完成槽，不丢弃完成。
 */
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "rtos_admin.h"
#include "lock_access.h"

volatile uint32_t g_rtos_admin_req_ok;
volatile uint32_t g_rtos_admin_req_reject;
volatile uint32_t g_rtos_admin_res_posted;
volatile uint32_t g_rtos_admin_res_drop;
volatile uint32_t g_rtos_admin_async_wait;
volatile uint32_t g_rtos_admin_async_accept;
volatile uint32_t g_rtos_admin_cancel_req;

/* 完成队列需容纳“每笔在途请求的终态 + 当前异步受理(WAIT)通知”，多留 1 槽。 */
#define RTOS_ADMIN_RES_DEPTH (RTOS_ADMIN_REQ_DEPTH + 1u)

static StaticQueue_t s_req_q_struct;
static StaticQueue_t s_res_q_struct;
static uint8_t s_req_q_storage[RTOS_ADMIN_REQ_DEPTH * sizeof(rtos_admin_req_t)];
static uint8_t s_res_q_storage[RTOS_ADMIN_RES_DEPTH * sizeof(rtos_admin_result_t)];
static QueueHandle_t s_req_q;
static QueueHandle_t s_res_q;
static TaskHandle_t s_notify_task;

static uint32_t s_inflight;      /* 已入队/执行中/待取结果（预留完成槽） */
static uint8_t s_pending_async;  /* 1=异步管理操作已受理，等待终态 */
static rtos_admin_req_t s_pending_req;
/* 会话断开/失效/超时：仅置标志，由 Input 任务在 rtos_admin_input_poll() 里取消录入。 */
static volatile uint8_t s_cancel_pending;

/* 管理会话守卫状态（由 rtos_admin_session_open/close 更新，Input 任务守卫读取）。 */
static uint32_t s_session_id;
static uint32_t s_session_mask;
static uint8_t s_session_active;

static int rtos_admin_guard(void *ctx, uint32_t session_id, uint8_t op)
{
    (void)ctx;
    if ((s_session_active == 0u) || (session_id == 0u) || (session_id != s_session_id))
    {
        return 0;
    }
    if ((op == 0u) || (op > 31u))
    {
        return 0;
    }
    return ((s_session_mask & (1u << op)) != 0u) ? 1 : 0;
}

int rtos_admin_start(void)
{
    s_req_q = xQueueCreateStatic(RTOS_ADMIN_REQ_DEPTH, sizeof(rtos_admin_req_t),
                                 s_req_q_storage, &s_req_q_struct);
    s_res_q = xQueueCreateStatic(RTOS_ADMIN_RES_DEPTH, sizeof(rtos_admin_result_t),
                                 s_res_q_storage, &s_res_q_struct);
    s_notify_task = NULL;
    s_inflight = 0u;
    s_pending_async = 0u;
    s_cancel_pending = 0u;
    memset(&s_pending_req, 0, sizeof(s_pending_req));
    s_session_id = 0u;
    s_session_mask = 0u;
    s_session_active = 0u;
    g_rtos_admin_req_ok = 0u;
    g_rtos_admin_req_reject = 0u;
    g_rtos_admin_res_posted = 0u;
    g_rtos_admin_res_drop = 0u;
    g_rtos_admin_async_wait = 0u;
    g_rtos_admin_async_accept = 0u;
    g_rtos_admin_cancel_req = 0u;
    if ((s_req_q == NULL) || (s_res_q == NULL))
    {
        return -1;
    }
    return 0;
}

int rtos_admin_session_open(uint32_t session_id, uint32_t op_mask)
{
    if ((session_id == 0u) || (op_mask == 0u))
    {
        return -1;
    }
    taskENTER_CRITICAL();
    s_session_id = session_id;
    s_session_mask = op_mask;
    s_session_active = 1u;
    taskEXIT_CRITICAL();
    lock_integ_bind_admin_guard(rtos_admin_guard, NULL);
    return 0;
}

int rtos_admin_auth_open(uint32_t session_id)
{
    return rtos_admin_session_open(session_id, RTOS_ADMIN_OP_MASK_ALL);
}

void rtos_admin_session_close(uint32_t session_id)
{
    uint8_t unbind = 0u;
    uint8_t closed = 0u;

    taskENTER_CRITICAL();
    if ((s_session_active != 0u) &&
        ((session_id == 0u) || (session_id == s_session_id)))
    {
        s_session_active = 0u;
        s_session_id = 0u;
        s_session_mask = 0u;
        closed = 1u;
    }
    if (s_session_active == 0u)
    {
        unbind = 1u;
    }
    if (closed != 0u)
    {
        /* 不在调用者（Net）任务直接调 lock_integ_admin_cancel：置标志交 Input 取消。 */
        s_cancel_pending = 1u;
        g_rtos_admin_cancel_req++;
    }
    taskEXIT_CRITICAL();
    if (unbind != 0u)
    {
        lock_integ_bind_admin_guard(NULL, NULL);
    }
}

int rtos_admin_rc_to_code(uint8_t op, int32_t rc)
{
    if (rc == 0)
    {
        return 0;
    }
    switch (rc)
    {
    case (int32_t)LOCK_ACCESS_ERR_AUTH:
        return 8;
    case (int32_t)LOCK_INTEG_ADMIN_ERR_BUSY:
        return 1;
    case (int32_t)LOCK_ACCESS_ERR_ARG:
    case (int32_t)LOCK_ACCESS_ERR_TIME:
        return 7;
    case (int32_t)LOCK_ACCESS_ERR_FULL:
        if ((op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL) ||
            (op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_REVOKE))
        {
            return 3;
        }
        if ((op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL) ||
            (op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE))
        {
            return 5;
        }
        return 1;
    case (int32_t)LOCK_ACCESS_ERR_NOTFOUND:
        if (op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_REVOKE)
        {
            return 4;
        }
        if ((op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL) ||
            (op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE))
        {
            return 5;
        }
        return 13;
    case (int32_t)LOCK_ACCESS_ERR_CONFLICT:
        return 10;
    case (int32_t)LOCK_ACCESS_ERR_STORE:
    case (int32_t)LOCK_ACCESS_ERR_STATE:
        return 1;
    case (int32_t)LOCK_INTEG_ADMIN_ERR_CANCELLED:
    case (int32_t)LOCK_INTEG_ADMIN_ERR_TIMEOUT:
    case (int32_t)LOCK_INTEG_ADMIN_ERR_MODULE:
        if ((op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL) ||
            (op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_REVOKE))
        {
            return 2;
        }
        return 5;
    default:
        return 1; /* 未列出的错误按 BUSY 处理，绝不映射为成功 */
    }
}

int rtos_admin_submit(const rtos_admin_req_t *req)
{
    int reserved = 0;

    if ((req == NULL) || (s_req_q == NULL))
    {
        g_rtos_admin_req_reject++;
        return RTOS_ADMIN_LINK_ERR_ARG;
    }
    if ((req->op < (uint8_t)LOCK_INTEG_ADMIN_OP_PIN_SET) ||
        (req->op > (uint8_t)LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK) ||
        (req->session_id == 0u))
    {
        g_rtos_admin_req_reject++;
        return RTOS_ADMIN_LINK_ERR_ARG;
    }
    if (req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_PIN_SET)
    {
        /* 入队前校验 PIN 文本完整性与 6～12 位数字，禁止截断或接受未结束字符串。 */
        uint8_t n = 0u;
        uint8_t i;

        while ((n <= (uint8_t)RTOS_ADMIN_PIN_CHARS) && (req->pin[n] != '\0'))
        {
            n++;
        }
        if ((n < (uint8_t)LOCK_PIN_MIN_LEN) || (n > (uint8_t)RTOS_ADMIN_PIN_CHARS))
        {
            g_rtos_admin_req_reject++;
            return RTOS_ADMIN_LINK_ERR_ARG;
        }
        for (i = 0u; i < n; i++)
        {
            if ((req->pin[i] < '0') || (req->pin[i] > '9'))
            {
                g_rtos_admin_req_reject++;
                return RTOS_ADMIN_LINK_ERR_ARG;
            }
        }
    }

    taskENTER_CRITICAL();
    if (s_inflight < RTOS_ADMIN_REQ_DEPTH)
    {
        s_inflight++;
        reserved = 1;
    }
    taskEXIT_CRITICAL();
    if (reserved == 0)
    {
        g_rtos_admin_req_reject++;
        return RTOS_ADMIN_LINK_ERR_BUSY;
    }
    if (xQueueSend(s_req_q, req, 0) != pdPASS)
    {
        taskENTER_CRITICAL();
        if (s_inflight > 0u) { s_inflight--; }
        taskEXIT_CRITICAL();
        g_rtos_admin_req_reject++;
        return RTOS_ADMIN_LINK_ERR_BUSY;
    }
    g_rtos_admin_req_ok++;
    return 0;
}

void rtos_admin_set_notify_task(TaskHandle_t task)
{
    taskENTER_CRITICAL();
    s_notify_task = task;
    taskEXIT_CRITICAL();
}

static void rtos_admin_post_result(const rtos_admin_req_t *req, int rc, uint16_t page,
                                   uint8_t kind, const uint8_t *uid, uint8_t uid_len)
{
    rtos_admin_result_t res;
    TaskHandle_t notify;

    memset(&res, 0, sizeof(res));
    res.req_id = req->req_id;
    res.op = req->op;
    res.rc = (int32_t)rc;
    res.page = page;
    res.kind = kind;
    if ((kind == RTOS_ADMIN_RES_FINAL) && (req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL) &&
        (rc == 0) && (uid != NULL) && ((uid_len == 4u) || (uid_len == 7u) || (uid_len == 10u)))
    {
        memcpy(res.uid, uid, uid_len);
        res.uid_len = uid_len;
    }
    if ((s_res_q != NULL) && (xQueueSend(s_res_q, &res, 0) == pdPASS))
    {
        g_rtos_admin_res_posted++;
        taskENTER_CRITICAL();
        notify = s_notify_task;
        taskEXIT_CRITICAL();
        if (notify != NULL)
        {
            (void)xTaskNotifyGive(notify);
        }
    }
    else
    {
        /* 预留槽保证正常不会走到这里；若发生，释放 inflight 并计数，绝不静默吞掉。 */
        g_rtos_admin_res_drop++;
        taskENTER_CRITICAL();
        if (s_inflight > 0u) { s_inflight--; }
        taskEXIT_CRITICAL();
    }
}

int rtos_admin_take_result(rtos_admin_result_t *out)
{
    if ((out == NULL) || (s_res_q == NULL))
    {
        return 0;
    }
    if (xQueueReceive(s_res_q, out, 0) != pdPASS)
    {
        return 0;
    }
    taskENTER_CRITICAL();
    if (s_inflight > 0u) { s_inflight--; }
    taskEXIT_CRITICAL();
    return 1;
}

int rtos_admin_wait_result(rtos_admin_result_t *out, uint32_t timeout_ms)
{
    if ((out == NULL) || (s_res_q == NULL))
    {
        return 0;
    }
    if (xQueueReceive(s_res_q, out, pdMS_TO_TICKS(timeout_ms)) != pdPASS)
    {
        return 0;
    }
    taskENTER_CRITICAL();
    if (s_inflight > 0u) { s_inflight--; }
    taskEXIT_CRITICAL();
    return 1;
}

void rtos_admin_input_poll(uint32_t now_ms)
{
    rtos_admin_req_t req;
    int rc;

    (void)now_ms;
    if (s_req_q == NULL)
    {
        return;
    }

    /* 会话断开/失效/超时：在 Input 任务上下文取消进行中的异步录入操作（第 41 轮修复）。
     * 取消后若 active 已清零，下面的终态分支当拍回报（CANCELLED=-20，不报成功）。 */
    if (s_cancel_pending != 0u)
    {
        s_cancel_pending = 0u;
        lock_integ_admin_cancel();
    }

    /* 异步操作优先回报终态：active==0 才算完成，_begin 受理不算完成。 */
    if (s_pending_async != 0u)
    {
        lock_integ_admin_status_t st;

        memset(&st, 0, sizeof(st));
        lock_integ_admin_status(&st);
        if (st.active != 0u)
        {
            return;
        }
        s_pending_async = 0u;
        rtos_admin_post_result(&s_pending_req, st.last_rc,
            ((s_pending_req.op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL) ||
             (s_pending_req.op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE))
                ? st.last_page : (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
            RTOS_ADMIN_RES_FINAL,
            ((s_pending_req.op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL) &&
             (st.last_rc == 0)) ? st.last_uid : NULL,
            ((s_pending_req.op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL) &&
             (st.last_rc == 0)) ? st.last_uid_len : 0u);
        return; /* 下一拍再取新请求，保证串行 */
    }

    if (xQueueReceive(s_req_q, &req, 0) != pdPASS)
    {
        return;
    }

    switch (req.op)
    {
    case LOCK_INTEG_ADMIN_OP_PIN_SET:
    {
        char pin[RTOS_ADMIN_PIN_CHARS + 1u];

        memcpy(pin, req.pin, sizeof(pin));
        pin[RTOS_ADMIN_PIN_CHARS] = '\0';
        rc = lock_integ_admin_pin_set(req.session_id, pin, req.user_id);
        memset(pin, 0, sizeof(pin));
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    }
    case LOCK_INTEG_ADMIN_OP_USER_UNBIND:
        rc = lock_integ_admin_user_unbind(req.session_id, req.user_id);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_CARD_REVOKE:
        rc = lock_integ_admin_card_revoke(req.session_id, req.uid, req.uid_len);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK:
        rc = lock_integ_admin_remote_unlock(req.session_id);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_CARD_ENROLL:
        rc = lock_integ_admin_card_enroll_begin(req.session_id, req.user_id, req.timeout_ms);
        if (rc == 0)
        {
            s_pending_req = req;
            s_pending_async = 1u;
            g_rtos_admin_async_wait++;
            g_rtos_admin_async_accept++;
            rtos_admin_post_result(&req, 0, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                                   RTOS_ADMIN_RES_ACCEPTED, NULL, 0u);
        }
        else
        {
            rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                                   RTOS_ADMIN_RES_FINAL, NULL, 0u);
        }
        break;
    case LOCK_INTEG_ADMIN_OP_FP_ENROLL:
        rc = lock_integ_admin_fp_enroll_begin(req.session_id, req.user_id, req.timeout_ms);
        if (rc == 0)
        {
            s_pending_req = req;
            s_pending_async = 1u;
            g_rtos_admin_async_wait++;
            g_rtos_admin_async_accept++;
            rtos_admin_post_result(&req, 0, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                                   RTOS_ADMIN_RES_ACCEPTED, NULL, 0u);
        }
        else
        {
            rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                                   RTOS_ADMIN_RES_FINAL, NULL, 0u);
        }
        break;
    case LOCK_INTEG_ADMIN_OP_FP_DELETE:
        rc = lock_integ_admin_fp_delete_begin(req.session_id, req.page, req.timeout_ms);
        if (rc == 0)
        {
            s_pending_req = req;
            s_pending_async = 1u;
            g_rtos_admin_async_wait++;
            g_rtos_admin_async_accept++;
            rtos_admin_post_result(&req, 0, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                                   RTOS_ADMIN_RES_ACCEPTED, NULL, 0u);
        }
        else
        {
            rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                                   RTOS_ADMIN_RES_FINAL, NULL, 0u);
        }
        break;
    default:
        rtos_admin_post_result(&req, (int)LOCK_ACCESS_ERR_ARG,
                               (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    }
}
#endif /* LOCK_INTEG */
