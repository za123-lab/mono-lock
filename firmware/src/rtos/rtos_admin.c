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
    /* TEMPPW 业务状态：lock_pin_temp_status_t 为正值（1..9），映射到 docs/04 §5 错误码。 */
    if (rc > 0)
    {
        switch (rc)
        {
        case LOCK_PIN_TEMP_ERR_PARAM:
        case LOCK_PIN_TEMP_ERR_TIME:
        case LOCK_PIN_TEMP_ERR_EXPIRED:
            return 7;
        case LOCK_PIN_TEMP_ERR_FULL:
            return 12;
        case LOCK_PIN_TEMP_ERR_DUPLICATE_NORMAL:
        case LOCK_PIN_TEMP_ERR_DUPLICATE_TEMP:
            return 10;
        case LOCK_PIN_TEMP_ERR_NOT_FOUND:
            return 4;
        case LOCK_PIN_TEMP_ERR_VERIFIER:
        case LOCK_PIN_TEMP_ERR_RANDOM:
            return 1; /* 校验/随机源不可用：按 BUSY，绝不回成功 */
        default:
            return 1;
        }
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
    case (int32_t)LOCK_ACCESS_ERR_CARD_NF:
        return 4; /* CARDBIND：卡片不存在 */
    case (int32_t)LOCK_ACCESS_ERR_FP_NF:
        return 5; /* FPBIND：指纹页不存在 */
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
        if (op >= (uint8_t)LOCK_INTEG_ADMIN_OP_USER_ADD)
        {
            return 13; /* 人员名额/编号历史耗尽 */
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
        if ((op == (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_GET) ||
            (op == (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_DEL))
        {
            return 4; /* 临时项不存在（CARD_NF 复用码 4，docs/04 §5） */
        }
        return 13;
    case (int32_t)LOCK_ACCESS_ERR_CONFLICT:
        return 10;
    case (int32_t)LOCK_ACCESS_ERR_STORE:
    case (int32_t)LOCK_ACCESS_ERR_FORMAT:
        return 14;
    case (int32_t)LOCK_ACCESS_ERR_STATE:
        return 1;
    case (int32_t)LOCK_INTEG_ADMIN_ERR_TIMEOUT:
        return 9;
    case (int32_t)LOCK_INTEG_ADMIN_ERR_CANCELLED:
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

/* 入队前 PIN 文本校验：6～12 位 ASCII 数字且 NUL 结尾（不截断、不接受未结束字符串）。 */
static int rtos_admin_pin_text_ok(const char *pin)
{
    uint8_t n = 0u;
    uint8_t i;

    while ((n <= (uint8_t)RTOS_ADMIN_PIN_CHARS) && (pin[n] != '\0'))
    {
        n++;
    }
    if ((n < (uint8_t)LOCK_PIN_MIN_LEN) || (n > (uint8_t)RTOS_ADMIN_PIN_CHARS))
    {
        return 0;
    }
    for (i = 0u; i < n; i++)
    {
        if ((pin[i] < '0') || (pin[i] > '9'))
        {
            return 0;
        }
    }
    return 1;
}

/* 入队前临时码 ref 校验：'t' + 16 位小写十六进制 + NUL（docs/04 §3）。 */
static int rtos_admin_temp_ref_ok(const char *ref)
{
    uint8_t i;

    if (ref[0] != 't')
    {
        return 0;
    }
    for (i = 1u; i < (uint8_t)LOCK_ACCESS_TEMP_REF_LEN; i++)
    {
        char c = ref[i];
        if (!(((c >= '0') && (c <= '9')) || ((c >= 'a') && (c <= 'f'))))
        {
            return 0;
        }
    }
    return (ref[LOCK_ACCESS_TEMP_REF_LEN] == '\0') ? 1 : 0;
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
        (req->op > (uint8_t)LOCK_INTEG_ADMIN_OP_PINBIND) ||
        (req->session_id == 0u))
    {
        g_rtos_admin_req_reject++;
        return RTOS_ADMIN_LINK_ERR_ARG;
    }
    if ((req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_USER_ADD) ||
        (req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_USER_RENAME))
    {
        /* 姓名须在 96 字节内以 NUL 结束且非空，禁止截断或脏缓冲入队。 */
        uint8_t n = 0u;
        while ((n <= (uint8_t)RTOS_ADMIN_NAME_MAX) && (req->name[n] != '\0'))
        {
            n++;
        }
        if ((n == 0u) || (n > (uint8_t)RTOS_ADMIN_NAME_MAX))
        {
            g_rtos_admin_req_reject++;
            return RTOS_ADMIN_LINK_ERR_ARG;
        }
    }
    if ((req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_PIN_SET) ||
        (req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_ADD))
    {
        /* 入队前校验 PIN 文本完整性与 6～12 位数字，禁止截断或接受未结束字符串。 */
        if (rtos_admin_pin_text_ok(req->pin) == 0)
        {
            g_rtos_admin_req_reject++;
            return RTOS_ADMIN_LINK_ERR_ARG;
        }
    }
    if (req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_DEL)
    {
        /* 入队前校验 ref 形态（'t'+16 位小写十六进制），避免脏引用进入管理队列。 */
        if (rtos_admin_temp_ref_ok(req->ref) == 0)
        {
            g_rtos_admin_req_reject++;
            return RTOS_ADMIN_LINK_ERR_ARG;
        }
    }
    if (req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_GET)
    {
        if (req->index >= (uint8_t)LOCK_PIN_POLICY_TEMP_MAX)
        {
            g_rtos_admin_req_reject++;
            return RTOS_ADMIN_LINK_ERR_ARG;
        }
    }
    if (req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET)
    {
        if (req->flag > 1u)
        {
            g_rtos_admin_req_reject++;
            return RTOS_ADMIN_LINK_ERR_ARG;
        }
    }
    if (req->op == (uint8_t)LOCK_INTEG_ADMIN_OP_PASSWORD_SET)
    {
        /* 改密：仅接受固定长度摘要（salt16/hash32）与合法迭代次数，拒绝脏数据入队。 */
        if ((req->salt_len != 16u) || (req->hash_len != 32u) ||
            (req->iterations == 0u) || (req->iterations > 1000000u))
        {
            g_rtos_admin_req_reject++;
            return RTOS_ADMIN_LINK_ERR_ARG;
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

static void rtos_admin_enqueue_result(const rtos_admin_result_t *res)
{
    TaskHandle_t notify;

    if ((s_res_q != NULL) && (xQueueSend(s_res_q, res, 0) == pdPASS))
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

static void rtos_admin_post_result(const rtos_admin_req_t *req, int rc, uint16_t page,
                                   uint8_t kind, const uint8_t *uid, uint8_t uid_len)
{
    rtos_admin_result_t res;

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
    rtos_admin_enqueue_result(&res);
}

/* 带查询数据（count/flag/expireSec/maxUses/left/ref）的 FINAL 结果；q 为 NULL 时等同普通 FINAL。 */
static void rtos_admin_post_query_result(const rtos_admin_req_t *req, int rc, uint8_t kind,
                                         const rtos_admin_result_t *q)
{
    rtos_admin_result_t res;

    memset(&res, 0, sizeof(res));
    res.req_id = req->req_id;
    res.op = req->op;
    res.rc = (int32_t)rc;
    res.page = (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE;
    res.kind = kind;
    if (q != NULL)
    {
        res.count = q->count;
        res.flag = q->flag;
        res.expire_sec = q->expire_sec;
        res.max_uses = q->max_uses;
        res.left = q->left;
        memcpy(res.ref, q->ref, sizeof(res.ref));
        res.user_id = q->user_id;
        res.found = q->found;
        res.enabled = q->enabled;
        memcpy(res.name, q->name, sizeof(res.name));
    }
    rtos_admin_enqueue_result(&res);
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
    case LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET:
    {
        int en = 0;
        rtos_admin_result_t q;

        memset(&q, 0, sizeof(q));
        rc = lock_integ_admin_mode_peek_get(req.session_id, &en);
        if (rc == 0) { q.flag = (en != 0) ? 1u : 0u; }
        rtos_admin_post_query_result(&req, rc, RTOS_ADMIN_RES_FINAL, &q);
        break;
    }
    case LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET:
        rc = lock_integ_admin_mode_peek_set(req.session_id, (int)req.flag);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_TEMP_ADD:
    {
        char ref[RTOS_ADMIN_TEMP_REF_CAP];
        rtos_admin_result_t q;

        memset(ref, 0, sizeof(ref));
        memset(&q, 0, sizeof(q));
        rc = lock_integ_admin_temp_add(req.session_id, req.pin, req.expire_sec, req.max_uses,
                                       ref, (uint32_t)sizeof(ref));
        memset(req.pin, 0, sizeof(req.pin));
        if (rc == 0) { memcpy(q.ref, ref, sizeof(q.ref)); }
        memset(ref, 0, sizeof(ref));
        rtos_admin_post_query_result(&req, rc, RTOS_ADMIN_RES_FINAL, &q);
        break;
    }
    case LOCK_INTEG_ADMIN_OP_TEMP_LIST:
    {
        uint16_t cnt = 0u;
        rtos_admin_result_t q;

        memset(&q, 0, sizeof(q));
        rc = lock_integ_admin_temp_list(req.session_id, &cnt);
        if (rc == 0) { q.count = cnt; }
        rtos_admin_post_query_result(&req, rc, RTOS_ADMIN_RES_FINAL, &q);
        break;
    }
    case LOCK_INTEG_ADMIN_OP_TEMP_GET:
    {
        lock_pin_temp_view_t v;
        rtos_admin_result_t q;

        memset(&v, 0, sizeof(v));
        memset(&q, 0, sizeof(q));
        rc = lock_integ_admin_temp_get(req.session_id, req.index, &v);
        if (rc == 0)
        {
            memcpy(q.ref, v.ref, sizeof(q.ref));
            q.expire_sec = v.expire_sec;
            q.max_uses = v.max_uses;
            q.left = v.left;
        }
        rtos_admin_post_query_result(&req, rc, RTOS_ADMIN_RES_FINAL, &q);
        break;
    }
    case LOCK_INTEG_ADMIN_OP_TEMP_DEL:
        rc = lock_integ_admin_temp_del(req.session_id, req.ref);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_TEMP_CLR:
        rc = lock_integ_admin_temp_clear(req.session_id);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_PASSWORD_SET:
        rc = lock_integ_admin_cred_store(req.session_id, req.salt, req.salt_len,
                                         req.hash, req.hash_len, req.iterations);
        memset(req.hash, 0, sizeof(req.hash));
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_USER_ADD:
        rc = lock_integ_admin_user_add(req.session_id, req.user_id, req.name);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_USER_LIST:
    {
        uint16_t cnt = 0u;
        rtos_admin_result_t q;

        memset(&q, 0, sizeof(q));
        rc = lock_integ_admin_user_count(req.session_id, &cnt);
        if (rc == 0) { q.count = cnt; }
        rtos_admin_post_query_result(&req, rc, RTOS_ADMIN_RES_FINAL, &q);
        break;
    }
    case LOCK_INTEG_ADMIN_OP_USER_GET:
    {
        rtos_admin_result_t q;

        memset(&q, 0, sizeof(q));
        rc = lock_integ_admin_user_get(req.session_id, req.user_id, q.name, (uint32_t)sizeof(q.name));
        rtos_admin_post_query_result(&req, rc, RTOS_ADMIN_RES_FINAL, &q);
        break;
    }
    case LOCK_INTEG_ADMIN_OP_USER_NEXT:
    {
        uint32_t uid = 0u;
        int en = 0;
        rtos_admin_result_t q;

        memset(&q, 0, sizeof(q));
        rc = lock_integ_admin_user_next(req.session_id, req.after_user_id, &uid,
                                        q.name, (uint32_t)sizeof(q.name), &en);
        if (rc == 0)
        {
            if (uid != 0u) { q.found = 1u; q.user_id = uid; }
            q.enabled = (en != 0) ? 1u : 0u;
        }
        rtos_admin_post_query_result(&req, rc, RTOS_ADMIN_RES_FINAL, &q);
        break;
    }
    case LOCK_INTEG_ADMIN_OP_USER_RENAME:
        rc = lock_integ_admin_user_rename(req.session_id, req.user_id, req.name);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_USER_SET_ENABLED:
        rc = lock_integ_admin_user_set_enabled(req.session_id, req.user_id, (int)req.flag);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_USER_DEL:
        rc = lock_integ_admin_user_delete(req.session_id, req.user_id);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_CARDBIND:
        rc = lock_integ_admin_card_bind(req.session_id, req.uid, req.uid_len, req.user_id);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_FPBIND:
        rc = lock_integ_admin_fp_bind(req.session_id, req.page, req.user_id);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    case LOCK_INTEG_ADMIN_OP_PINBIND:
        rc = lock_integ_admin_pin_bind(req.session_id, req.user_id);
        rtos_admin_post_result(&req, rc, (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    default:
        rtos_admin_post_result(&req, (int)LOCK_ACCESS_ERR_ARG,
                               (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE,
                               RTOS_ADMIN_RES_FINAL, NULL, 0u);
        break;
    }
}
#endif /* LOCK_INTEG */
