/*
 * test_rtos_admin.c — 01 RTOS 共享接线单测（主机替身）。
 *
 * 验证 rtos_admin.c 的契约：
 *   1) 未绑定/不匹配/无权限会话 → rc=-8，不执行、不报成功；
 *   2) 会话绑定调用 lock_integ_bind_admin_guard，关闭后解绑；
 *   3) 存储未就绪/写失败 → rc=-5，不报成功；
 *   4) 异步 _begin 返回 0 仅受理：active 期间无完成结果；终态才按 last_rc/last_page 回报；
 *   5) 同步/异步串行执行，req_id/op 原样回填；队列满/参数非法拒绝入队；
 *   6) 完成通知计数、PIN 缓冲强制 NUL 结尾。
 */
#include <stdio.h>
#include <string.h>
#include "rtos_admin.h"
#include "lock_access.h"

volatile uint32_t g_stub_notify_count;

/* ---------------- lock_integ 管理 API 替身 ---------------- */
static lock_integ_admin_guard_fn g_guard_fn;
static void *g_guard_ctx;
static int g_bind_calls;
static int g_store_ready = 1;
static int g_write_fail;
static int g_pin_rc;
static int g_sync_rc;
static int g_begin_rc;
static uint32_t g_exec_count;
static uint8_t g_exec_ops[16];
static char g_last_pin[LOCK_PIN_TEXT_CAP];
static uint32_t g_last_user;
static uint16_t g_last_page;
static uint8_t g_last_uid[10];
static uint8_t g_last_uid_len;

static uint8_t g_async_active;
static uint8_t g_async_op;
static int g_async_last_rc;
static uint16_t g_async_last_page;
static int g_cancel_calls;
static int g_cancel_effect = 1;
static int g_remote_busy;

/* TEMPPW / MODE（op8..14）替身状态。 */
static int g_peek_value;
static int g_peek_rc;
static int g_temp_add_rc;
static int g_temp_list_rc;
static int g_temp_get_rc;
static int g_temp_del_rc;
static int g_temp_clear_rc;
static uint16_t g_temp_count;
static lock_pin_temp_view_t g_temp_view;
static char g_last_ref[RTOS_ADMIN_TEMP_REF_CAP];
static char g_last_temp_pin[LOCK_PIN_TEXT_CAP];
/* op15 改密替身状态 */
static int g_cred_store_rc;
static int g_cred_calls;
static uint8_t g_last_cred_salt[16];
static uint8_t g_last_cred_hash[32];
static uint32_t g_last_cred_iter;

static void reset_fakes(void)
{
    g_guard_fn = NULL;
    g_guard_ctx = NULL;
    g_bind_calls = 0;
    g_store_ready = 1;
    g_write_fail = 0;
    g_pin_rc = 0;
    g_sync_rc = 0;
    g_begin_rc = 0;
    g_exec_count = 0u;
    memset(g_exec_ops, 0, sizeof(g_exec_ops));
    memset(g_last_pin, 0, sizeof(g_last_pin));
    g_last_user = 0u;
    g_last_page = LOCK_INTEG_ADMIN_PAGE_NONE;
    memset(g_last_uid, 0, sizeof(g_last_uid));
    g_last_uid_len = 0u;
    g_async_active = 0u;
    g_async_op = 0u;
    g_async_last_rc = 0;
    g_async_last_page = LOCK_INTEG_ADMIN_PAGE_NONE;
    g_cancel_calls = 0;
    g_cancel_effect = 1;
    g_remote_busy = 0;
    g_peek_value = 0;
    g_peek_rc = 0;
    g_temp_add_rc = 0;
    g_temp_list_rc = 0;
    g_temp_get_rc = 0;
    g_temp_del_rc = 0;
    g_temp_clear_rc = 0;
    g_temp_count = 0u;
    memset(&g_temp_view, 0, sizeof(g_temp_view));
    memset(g_last_ref, 0, sizeof(g_last_ref));
    memset(g_last_temp_pin, 0, sizeof(g_last_temp_pin));
    g_cred_store_rc = 0;
    g_cred_calls = 0;
    memset(g_last_cred_salt, 0, sizeof(g_last_cred_salt));
    memset(g_last_cred_hash, 0, sizeof(g_last_cred_hash));
    g_last_cred_iter = 0u;
    g_stub_notify_count = 0u;
}

static void record_exec(uint8_t op)
{
    if (g_exec_count < 16u)
    {
        g_exec_ops[g_exec_count] = op;
    }
    g_exec_count++;
}

static int fake_authorized(uint32_t session_id, uint8_t op)
{
    if (g_guard_fn == NULL)
    {
        return 0;
    }
    return (g_guard_fn(g_guard_ctx, session_id, op) != 0) ? 1 : 0;
}

static int fake_store_ready(void)
{
    if ((g_store_ready == 0) || (g_write_fail != 0))
    {
        return LOCK_ACCESS_ERR_STORE;
    }
    return 0;
}

void lock_integ_bind_admin_guard(lock_integ_admin_guard_fn fn, void *ctx)
{
    g_guard_fn = fn;
    g_guard_ctx = (fn != NULL) ? ctx : NULL;
    g_bind_calls++;
}

void lock_integ_admin_status(lock_integ_admin_status_t *out)
{
    out->active = g_async_active;
    out->op = g_async_op;
    out->stage = 0u;
    out->last_rc = g_async_last_rc;
    out->last_page = g_async_last_page;
    out->last_uid_len = g_last_uid_len;
    memset(out->last_uid, 0, sizeof(out->last_uid));
    if (g_last_uid_len <= sizeof(out->last_uid))
    {
        memcpy(out->last_uid, g_last_uid, g_last_uid_len);
    }
}

int lock_integ_admin_pin_set(uint32_t session_id, const char *pin_text, uint32_t user_id)
{
    int ready;

    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_PIN_SET) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0)
    {
        return ready;
    }
    record_exec(LOCK_INTEG_ADMIN_OP_PIN_SET);
    memset(g_last_pin, 0, sizeof(g_last_pin));
    if (pin_text != NULL)
    {
        strncpy(g_last_pin, pin_text, sizeof(g_last_pin) - 1u);
    }
    g_last_user = user_id;
    return g_pin_rc;
}

int lock_integ_admin_user_unbind(uint32_t session_id, uint32_t user_id)
{
    int ready;

    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_USER_UNBIND) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0)
    {
        return ready;
    }
    record_exec(LOCK_INTEG_ADMIN_OP_USER_UNBIND);
    g_last_user = user_id;
    return g_sync_rc;
}

int lock_integ_admin_card_revoke(uint32_t session_id, const uint8_t *uid, uint8_t uid_len)
{
    int ready;

    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_CARD_REVOKE) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0)
    {
        return ready;
    }
    record_exec(LOCK_INTEG_ADMIN_OP_CARD_REVOKE);
    if ((uid != NULL) && (uid_len <= sizeof(g_last_uid)))
    {
        memcpy(g_last_uid, uid, uid_len);
        g_last_uid_len = uid_len;
    }
    return g_sync_rc;
}

static int fake_begin(uint32_t session_id, uint8_t op, uint16_t page)
{
    int ready;

    if (fake_authorized(session_id, op) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0)
    {
        return ready;
    }
    if (g_async_active != 0u)
    {
        return LOCK_INTEG_ADMIN_ERR_BUSY;
    }
    if (g_begin_rc != 0)
    {
        return g_begin_rc;
    }
    record_exec(op);
    g_async_active = 1u;
    g_async_op = op;
    g_async_last_rc = 0;
    g_async_last_page = LOCK_INTEG_ADMIN_PAGE_NONE;
    g_last_page = page;
    return 0;
}

int lock_integ_admin_card_enroll_begin(uint32_t session_id, uint32_t user_id, uint32_t timeout_ms)
{
    (void)timeout_ms;
    g_last_user = user_id;
    return fake_begin(session_id, LOCK_INTEG_ADMIN_OP_CARD_ENROLL, LOCK_INTEG_ADMIN_PAGE_NONE);
}

int lock_integ_admin_fp_enroll_begin(uint32_t session_id, uint32_t user_id, uint32_t timeout_ms)
{
    (void)timeout_ms;
    g_last_user = user_id;
    return fake_begin(session_id, LOCK_INTEG_ADMIN_OP_FP_ENROLL, LOCK_INTEG_ADMIN_PAGE_NONE);
}

int lock_integ_admin_fp_delete_begin(uint32_t session_id, uint16_t page, uint32_t timeout_ms)
{
    (void)timeout_ms;
    return fake_begin(session_id, LOCK_INTEG_ADMIN_OP_FP_DELETE, page);
}

int lock_integ_admin_remote_unlock(uint32_t session_id)
{
    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    if ((g_remote_busy != 0) || (g_async_active != 0u))
    {
        return LOCK_INTEG_ADMIN_ERR_BUSY;
    }
    record_exec(LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK);
    return 0;
}

void lock_integ_admin_cancel(void)
{
    g_cancel_calls++;
    if ((g_async_active != 0u) && (g_cancel_effect != 0))
    {
        g_async_active = 0u;
        g_async_last_rc = LOCK_INTEG_ADMIN_ERR_CANCELLED;
    }
}

/* ---- TEMPPW / MODE（op8..14）替身：遵循 fake_authorized/fake_store_ready/record_exec 约定 ---- */
int lock_integ_admin_mode_peek_get(uint32_t session_id, int *enabled)
{
    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    if (g_peek_rc != 0) { return g_peek_rc; }
    record_exec(LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET);
    if (enabled != NULL) { *enabled = g_peek_value; }
    return 0;
}

int lock_integ_admin_mode_peek_set(uint32_t session_id, int enabled)
{
    int ready;

    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0) { return ready; }
    record_exec(LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET);
    if (g_peek_rc == 0) { g_peek_value = (enabled != 0) ? 1 : 0; }
    return g_peek_rc;
}

int lock_integ_admin_temp_add(uint32_t session_id, const char *pin_text,
                              uint32_t expire_sec, uint16_t max_uses,
                              char *ref_out, uint32_t ref_cap)
{
    int ready;

    (void)expire_sec;
    (void)max_uses;
    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_TEMP_ADD) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0) { return ready; }
    record_exec(LOCK_INTEG_ADMIN_OP_TEMP_ADD);
    memset(g_last_temp_pin, 0, sizeof(g_last_temp_pin));
    if (pin_text != NULL) { strncpy(g_last_temp_pin, pin_text, sizeof(g_last_temp_pin) - 1u); }
    if ((g_temp_add_rc == 0) && (ref_out != NULL) && (ref_cap >= (uint32_t)RTOS_ADMIN_TEMP_REF_CAP))
    {
        const char *ref = "t0123456789abcdef";
        strncpy(ref_out, ref, ref_cap - 1u);
        ref_out[ref_cap - 1u] = '\0';
    }
    return g_temp_add_rc;
}

int lock_integ_admin_temp_list(uint32_t session_id, uint16_t *count)
{
    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_TEMP_LIST) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    if (count == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (g_temp_list_rc != 0) { return g_temp_list_rc; }
    record_exec(LOCK_INTEG_ADMIN_OP_TEMP_LIST);
    *count = g_temp_count;
    return 0;
}

int lock_integ_admin_temp_get(uint32_t session_id, uint8_t index, lock_pin_temp_view_t *out)
{
    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_TEMP_GET) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    if (out == NULL) { return LOCK_ACCESS_ERR_ARG; }
    if (g_temp_get_rc != 0) { return g_temp_get_rc; }
    record_exec(LOCK_INTEG_ADMIN_OP_TEMP_GET);
    (void)index;
    *out = g_temp_view;
    return 0;
}

int lock_integ_admin_temp_del(uint32_t session_id, const char *ref)
{
    int ready;

    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_TEMP_DEL) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0) { return ready; }
    record_exec(LOCK_INTEG_ADMIN_OP_TEMP_DEL);
    memset(g_last_ref, 0, sizeof(g_last_ref));
    if (ref != NULL) { strncpy(g_last_ref, ref, sizeof(g_last_ref) - 1u); }
    return g_temp_del_rc;
}

int lock_integ_admin_temp_clear(uint32_t session_id)
{
    int ready;

    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_TEMP_CLR) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0) { return ready; }
    record_exec(LOCK_INTEG_ADMIN_OP_TEMP_CLR);
    return g_temp_clear_rc;
}

int lock_integ_admin_cred_store(uint32_t session_id, const uint8_t *salt, uint8_t salt_len,
                                const uint8_t *hash, uint8_t hash_len, uint32_t iterations)
{
    int ready;

    if (fake_authorized(session_id, LOCK_INTEG_ADMIN_OP_PASSWORD_SET) == 0)
    {
        return LOCK_ACCESS_ERR_AUTH;
    }
    ready = fake_store_ready();
    if (ready != 0) { return ready; }
    record_exec(LOCK_INTEG_ADMIN_OP_PASSWORD_SET);
    if ((salt != NULL) && (salt_len == 16u)) { memcpy(g_last_cred_salt, salt, 16u); }
    if ((hash != NULL) && (hash_len == 32u)) { memcpy(g_last_cred_hash, hash, 32u); }
    g_last_cred_iter = iterations;
    g_cred_calls++;
    return g_cred_store_rc;
}

/* ---------------- 测试框架 ---------------- */
static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void make_req(rtos_admin_req_t *r, uint32_t req_id, uint32_t sid, uint8_t op)
{
    memset(r, 0, sizeof(*r));
    r->req_id = req_id;
    r->session_id = sid;
    r->op = op;
    r->page = LOCK_INTEG_ADMIN_PAGE_NONE;
}

static void test_unauthorized_and_guard(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;

    reset_fakes();
    CHECK(rtos_admin_start() == 0);
    /* 1) 默认未绑定守卫：入队成功但执行返回 -8，不得成功。 */
    make_req(&req, 11u, 0x1111u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "123456", 6u);
    req.user_id = 3u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 11u && res.op == LOCK_INTEG_ADMIN_OP_PIN_SET);
    CHECK(res.rc == LOCK_ACCESS_ERR_AUTH);
    CHECK(res.page == LOCK_INTEG_ADMIN_PAGE_NONE);
    CHECK(g_exec_count == 0u);
    CHECK(g_bind_calls == 0);

    /* 2) 鉴权成立后 open：绑定守卫，bit1 只允许 PIN_SET。 */
    CHECK(rtos_admin_session_open(0x1111u, (1u << 1)) == 0);
    CHECK(g_bind_calls == 1 && g_guard_fn != NULL);
    CHECK(g_guard_fn(g_guard_ctx, 0x1111u, 1u) == 1);
    CHECK(g_guard_fn(g_guard_ctx, 0x1111u, 3u) == 0);
    CHECK(g_guard_fn(g_guard_ctx, 0x2222u, 1u) == 0);

    /* 允许的 PIN_SET：按实际长度（6～12 位）完整传递并回填 req_id。 */
    make_req(&req, 12u, 0x1111u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "012345", 6u);
    req.pin[6] = '\0';
    req.user_id = 7u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 12u && res.op == LOCK_INTEG_ADMIN_OP_PIN_SET && res.rc == 0);
    CHECK(strcmp(g_last_pin, "012345") == 0);
    CHECK(g_last_user == 7u);
    CHECK(g_exec_count == 1u && g_exec_ops[0] == LOCK_INTEG_ADMIN_OP_PIN_SET);

    /* 12 位（含前导零）不截断，完整进入管理 API。 */
    make_req(&req, 16u, 0x1111u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "001234567890", 12u);
    req.pin[12] = '\0';
    req.user_id = 8u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 16u && res.rc == 0);
    CHECK(strcmp(g_last_pin, "001234567890") == 0);
    CHECK(g_last_user == 8u);

    /* 非法 PIN 文本在入队前拒绝，不截断、不为缺 NUL 的缓冲补零后放行。 */
    make_req(&req, 17u, 0x1111u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memset(req.pin, 'A', sizeof(req.pin)); /* 无 NUL：拒绝 */
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    make_req(&req, 18u, 0x1111u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "12345", 5u);
    req.pin[5] = '\0'; /* 5 位：拒绝 */
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    make_req(&req, 19u, 0x1111u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "12345A", 6u);
    req.pin[6] = '\0'; /* 非数字：拒绝 */
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    make_req(&req, 20u, 0x1111u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "1234567890123", 13u); /* 13 位填满 13 字节无 NUL：拒绝，不截断为 12 位 */
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    CHECK(g_exec_count == 2u);

    /* 会话不匹配 / op 未授权 → -8，不执行。 */
    make_req(&req, 13u, 0x2222u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "123456", 6u);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_AUTH);
    make_req(&req, 14u, 0x1111u, LOCK_INTEG_ADMIN_OP_CARD_ENROLL);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_AUTH);
    CHECK(g_exec_count == 2u);

    /* 关闭不匹配会话不解绑；关闭匹配会话后解绑，后续拒绝。 */
    rtos_admin_session_close(0x2222u);
    CHECK(g_guard_fn != NULL);
    rtos_admin_session_close(0x1111u);
    CHECK(g_guard_fn == NULL);
    make_req(&req, 15u, 0x1111u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "123456", 6u);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_AUTH);
    CHECK(rtos_admin_session_open(0u, 0x7Eu) != 0);
    CHECK(rtos_admin_session_open(0x3333u, 0u) != 0);
}

static void test_store_errors(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;
    uint8_t uid[4] = {1u, 2u, 3u, 4u};

    reset_fakes();
    CHECK(rtos_admin_start() == 0);
    CHECK(rtos_admin_session_open(0xABCDu, 0x7Eu) == 0);

    /* 存储未就绪：同步/异步均 -5，不得成功、不得开始异步。 */
    g_store_ready = 0;
    make_req(&req, 21u, 0xABCDu, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "123456", 6u);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_STORE);
    make_req(&req, 22u, 0xABCDu, LOCK_INTEG_ADMIN_OP_CARD_ENROLL);
    req.user_id = 1u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_STORE);
    CHECK(g_async_active == 0u && g_exec_count == 0u);

    /* 写失败：同步/撤销/异步均 -5，不报成功。 */
    g_store_ready = 1;
    g_write_fail = 1;
    make_req(&req, 23u, 0xABCDu, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "654321", 6u);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_STORE);
    make_req(&req, 24u, 0xABCDu, LOCK_INTEG_ADMIN_OP_CARD_REVOKE);
    memcpy(req.uid, uid, sizeof(uid));
    req.uid_len = 4u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_STORE);
    make_req(&req, 25u, 0xABCDu, LOCK_INTEG_ADMIN_OP_FP_ENROLL);
    req.user_id = 2u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_STORE);
    CHECK(g_async_active == 0u);
    CHECK(g_exec_count == 0u);
}

static void test_async_terminal_only(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;

    reset_fakes();
    CHECK(rtos_admin_start() == 0);
    CHECK(rtos_admin_session_open(0x1001u, 0x7Eu) == 0);

    /* 录卡：_begin 受理(0) 先发 ACCEPTED(WAIT)；active=1 期间无 FINAL 结果。 */
    make_req(&req, 31u, 0x1001u, LOCK_INTEG_ADMIN_OP_CARD_ENROLL);
    req.user_id = 9u;
    req.timeout_ms = 5000u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(g_async_active == 1u && g_exec_count == 1u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 31u && res.op == LOCK_INTEG_ADMIN_OP_CARD_ENROLL);
    CHECK(res.kind == RTOS_ADMIN_RES_ACCEPTED && res.rc == 0);
    rtos_admin_input_poll(10u);
    CHECK(rtos_admin_take_result(&res) == 0);

    /* 终态成功才回报 FINAL rc=0（受理不等于完成），并回传真实 UID。 */
    g_async_active = 0u;
    g_async_last_rc = 0;
    g_async_last_page = LOCK_INTEG_ADMIN_PAGE_NONE;
    g_last_uid[0] = 1u; g_last_uid[1] = 2u; g_last_uid[2] = 3u; g_last_uid[3] = 4u;
    g_last_uid_len = 4u;
    rtos_admin_input_poll(20u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 31u && res.op == LOCK_INTEG_ADMIN_OP_CARD_ENROLL);
    CHECK(res.kind == RTOS_ADMIN_RES_FINAL && res.rc == 0);
    CHECK(res.page == LOCK_INTEG_ADMIN_PAGE_NONE);
    CHECK(res.uid_len == 4u && res.uid[0] == 1u && res.uid[3] == 4u);

    /* 录指纹终态超时：必须回报 FINAL -21，不能报成功。 */
    make_req(&req, 32u, 0x1001u, LOCK_INTEG_ADMIN_OP_FP_ENROLL);
    req.user_id = 9u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(30u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 32u && res.kind == RTOS_ADMIN_RES_ACCEPTED);
    g_async_active = 0u;
    g_async_last_rc = LOCK_INTEG_ADMIN_ERR_TIMEOUT;
    rtos_admin_input_poll(40u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 32u && res.op == LOCK_INTEG_ADMIN_OP_FP_ENROLL);
    CHECK(res.kind == RTOS_ADMIN_RES_FINAL && res.rc == LOCK_INTEG_ADMIN_ERR_TIMEOUT);
    CHECK(res.page == LOCK_INTEG_ADMIN_PAGE_NONE);

    /* 删指纹终态成功：回填目标页号；先有 ACCEPTED 再有 FINAL。 */
    make_req(&req, 33u, 0x1001u, LOCK_INTEG_ADMIN_OP_FP_DELETE);
    req.page = 42u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(50u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.kind == RTOS_ADMIN_RES_ACCEPTED);
    CHECK(g_last_page == 42u);
    g_async_active = 0u;
    g_async_last_rc = 0;
    g_async_last_page = 42u;
    rtos_admin_input_poll(60u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 33u && res.op == LOCK_INTEG_ADMIN_OP_FP_DELETE);
    CHECK(res.kind == RTOS_ADMIN_RES_FINAL && res.rc == 0 && res.page == 42u);

    /* begin 立即拒绝：立刻产生 FINAL 失败结果，不进入 pending、不发 ACCEPTED。 */
    g_begin_rc = LOCK_INTEG_ADMIN_ERR_MODULE;
    make_req(&req, 34u, 0x1001u, LOCK_INTEG_ADMIN_OP_FP_ENROLL);
    req.user_id = 4u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(70u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 34u && res.kind == RTOS_ADMIN_RES_FINAL);
    CHECK(res.rc == LOCK_INTEG_ADMIN_ERR_MODULE);
    CHECK(g_async_active == 0u);
}

static void test_serial_and_queue(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;
    uint8_t uid[4] = {9u, 8u, 7u, 6u};
    uint32_t i;

    reset_fakes();
    CHECK(rtos_admin_start() == 0);
    CHECK(rtos_admin_session_open(0x2002u, 0x7Eu) == 0);
    rtos_admin_set_notify_task((TaskHandle_t)0x1234);
    g_pin_rc = 0;
    g_sync_rc = 0;

    make_req(&req, 41u, 0x2002u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "111111", 6u);
    CHECK(rtos_admin_submit(&req) == 0);
    make_req(&req, 42u, 0x2002u, LOCK_INTEG_ADMIN_OP_USER_UNBIND);
    req.user_id = 5u;
    CHECK(rtos_admin_submit(&req) == 0);
    make_req(&req, 43u, 0x2002u, LOCK_INTEG_ADMIN_OP_CARD_REVOKE);
    memcpy(req.uid, uid, sizeof(uid));
    req.uid_len = 4u;
    CHECK(rtos_admin_submit(&req) == 0);
    make_req(&req, 44u, 0x2002u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "222222", 6u);
    CHECK(rtos_admin_submit(&req) == 0);

    /* 队列满（inflight=4）→ 拒绝入队，不丢完成。 */
    make_req(&req, 45u, 0x2002u, LOCK_INTEG_ADMIN_OP_USER_UNBIND);
    req.user_id = 6u;
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_BUSY);

    /* 每拍只执行一条，按提交顺序；req_id 原样回填。 */
    for (i = 0u; i < 4u; i++)
    {
        rtos_admin_input_poll(i * 10u);
        CHECK(g_exec_count == i + 1u);
        CHECK(rtos_admin_take_result(&res) == 1);
        CHECK(res.req_id == 41u + i);
    }
    CHECK(g_exec_ops[0] == LOCK_INTEG_ADMIN_OP_PIN_SET);
    CHECK(g_exec_ops[1] == LOCK_INTEG_ADMIN_OP_USER_UNBIND);
    CHECK(g_exec_ops[2] == LOCK_INTEG_ADMIN_OP_CARD_REVOKE);
    CHECK(g_exec_ops[3] == LOCK_INTEG_ADMIN_OP_PIN_SET);
    CHECK(g_last_uid_len == 4u && g_last_uid[0] == 9u);
    CHECK(g_stub_notify_count == 4u);
    CHECK(rtos_admin_take_result(&res) == 0);

    /* 取完结果后 inflight 释放，可继续投递。 */
    make_req(&req, 46u, 0x2002u, LOCK_INTEG_ADMIN_OP_USER_UNBIND);
    req.user_id = 8u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(100u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.req_id == 46u);

    /* 非法参数拒绝。 */
    CHECK(rtos_admin_submit(NULL) == RTOS_ADMIN_LINK_ERR_ARG);
    make_req(&req, 47u, 0u, LOCK_INTEG_ADMIN_OP_PIN_SET);
    memcpy(req.pin, "123456", 6u);
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    make_req(&req, 48u, 0x2002u, 0u);
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    make_req(&req, 49u, 0x2002u, 15u); /* op 超出合法上界（docs/43 §3 扩展为 1..14）*/
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
}

/* 第 41 轮修复：会话关闭时只置取消标志，由 Input 上下文调 lock_integ_admin_cancel()，
 * 随后既有终态分支回报 CANCELLED(-20)，不报成功。 */
static void test_session_close_cancels_in_input(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;

    reset_fakes();
    CHECK(rtos_admin_start() == 0);
    CHECK(rtos_admin_auth_open(0x3003u) == 0);
    CHECK(g_bind_calls == 1 && g_guard_fn != NULL);
    CHECK(g_guard_fn(g_guard_ctx, 0x3003u, 7u) == 1); /* 完整会话含 op7 远程开锁 */

    make_req(&req, 61u, 0x3003u, LOCK_INTEG_ADMIN_OP_CARD_ENROLL);
    req.user_id = 8u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.kind == RTOS_ADMIN_RES_ACCEPTED && res.rc == 0);
    CHECK(g_async_active == 1u && g_cancel_calls == 0);

    /* 模拟 Net 任务会话断开：绝不在此处直接调用 lock_integ_admin_cancel。 */
    rtos_admin_session_close(0x3003u);
    CHECK(g_guard_fn == NULL);
    CHECK(g_cancel_calls == 0);
    CHECK(g_async_active == 1u); /* 取消尚未执行：旧录入未被 Net 任务直接触碰 */

    /* Input 任务下一次轮询：取消 → active=0 → 终态 FINAL rc=-20。 */
    rtos_admin_input_poll(10u);
    CHECK(g_cancel_calls == 1);
    CHECK(g_async_active == 0u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 61u && res.kind == RTOS_ADMIN_RES_FINAL);
    CHECK(res.rc == LOCK_INTEG_ADMIN_ERR_CANCELLED);

    /* 指纹类取消需等模块下一拍返回 CANCELLED（active 仍为 1）：不发 FINAL、不报成功。 */
    CHECK(rtos_admin_auth_open(0x3004u) == 0);
    make_req(&req, 62u, 0x3004u, LOCK_INTEG_ADMIN_OP_FP_ENROLL);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(20u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.kind == RTOS_ADMIN_RES_ACCEPTED);
    g_cancel_effect = 0; /* 模拟 fp_auth_admin_cancel 仅置位，下一拍才结束 */
    rtos_admin_session_close(0u);
    CHECK(g_cancel_calls == 1);
    rtos_admin_input_poll(30u);
    CHECK(g_cancel_calls == 2);
    CHECK(rtos_admin_take_result(&res) == 0);
    g_async_active = 0u;
    g_async_last_rc = LOCK_INTEG_ADMIN_ERR_CANCELLED;
    rtos_admin_input_poll(40u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.req_id == 62u && res.kind == RTOS_ADMIN_RES_FINAL);
    CHECK(res.rc == LOCK_INTEG_ADMIN_ERR_CANCELLED);
    g_cancel_effect = 1;
}

/* op7 管理员授权远程开锁：守卫校验 + 仅待机/空闲受理（由真实 lock_integ 返回 -23），不伪造成功。 */
static void test_remote_unlock_op7(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;

    reset_fakes();
    CHECK(rtos_admin_start() == 0);
    make_req(&req, 71u, 0u, LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK);
    req.session_id = 0x4004u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.kind == RTOS_ADMIN_RES_FINAL && res.rc == LOCK_ACCESS_ERR_AUTH);

    CHECK(rtos_admin_auth_open(0x4004u) == 0);
    g_remote_busy = 1;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(10u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.op == LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK);
    CHECK(res.rc == LOCK_INTEG_ADMIN_ERR_BUSY);
    CHECK(g_exec_count == 0u); /* 非待机未执行 */

    g_remote_busy = 0;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(20u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.rc == 0 && g_exec_count == 1u);
    CHECK(g_exec_ops[0] == LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK);
}

/* docs/38 §4.2 真实 C 返回码 → 协议码映射。 */
static void test_rc_to_code(void)
{
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, 0) == 0);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, LOCK_ACCESS_ERR_AUTH) == 8);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, LOCK_INTEG_ADMIN_ERR_BUSY) == 1);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, LOCK_ACCESS_ERR_ARG) == 7);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_CARD_ENROLL, LOCK_ACCESS_ERR_FULL) == 3);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_FP_ENROLL, LOCK_ACCESS_ERR_FULL) == 5);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_CARD_REVOKE, LOCK_ACCESS_ERR_NOTFOUND) == 4);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_FP_DELETE, LOCK_ACCESS_ERR_NOTFOUND) == 5);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, LOCK_ACCESS_ERR_NOTFOUND) == 13);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_CARD_ENROLL, LOCK_ACCESS_ERR_NOTFOUND) == 13);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, LOCK_ACCESS_ERR_CONFLICT) == 10);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, LOCK_ACCESS_ERR_STORE) == 14);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, LOCK_ACCESS_ERR_STATE) == 1);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_CARD_ENROLL, LOCK_INTEG_ADMIN_ERR_CANCELLED) == 2);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_FP_ENROLL, LOCK_INTEG_ADMIN_ERR_TIMEOUT) == 9);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_FP_DELETE, LOCK_INTEG_ADMIN_ERR_MODULE) == 5);
    /* 未列出的错误不得映射为成功。 */
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_PIN_SET, -99) != 0);
    /* TEMPPW 业务状态（正值 1..9，lock_pin_temp_status_t）→ docs/04 §5 协议码。 */
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_ADD, LOCK_PIN_TEMP_ERR_PARAM) == 7);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_ADD, LOCK_PIN_TEMP_ERR_TIME) == 7);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_ADD, LOCK_PIN_TEMP_ERR_EXPIRED) == 7);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_ADD, LOCK_PIN_TEMP_ERR_FULL) == 12);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_ADD, LOCK_PIN_TEMP_ERR_DUPLICATE_NORMAL) == 10);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_ADD, LOCK_PIN_TEMP_ERR_DUPLICATE_TEMP) == 10);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_ADD, LOCK_PIN_TEMP_ERR_NOT_FOUND) == 4);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_ADD, LOCK_PIN_TEMP_ERR_RANDOM) == 1);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_GET, LOCK_ACCESS_ERR_NOTFOUND) == 4);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_TEMP_DEL, LOCK_ACCESS_ERR_NOTFOUND) == 4);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET, LOCK_ACCESS_ERR_AUTH) == 8);
    CHECK(rtos_admin_rc_to_code(LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET, LOCK_ACCESS_ERR_STORE) == 14);
}

/* docs/43 §3：TEMPPW / MODE（op8..14）经管理队列串行执行、会话复查、查询结果回填。 */
static void test_temp_mode_admin(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;
    uint32_t sid = 0x5005u;

    reset_fakes();
    CHECK(rtos_admin_start() == 0);

    /* 1) 未授权（未绑定会话）：入队成功但执行返回 -8，不得伪成功。 */
    make_req(&req, 801u, sid, LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.op == LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET && res.rc == LOCK_ACCESS_ERR_AUTH);

    /* 授权完整会话（含 op8..14）。 */
    CHECK(rtos_admin_auth_open(sid) == 0);
    CHECK(g_guard_fn(g_guard_ctx, sid, 8u) == 1);
    CHECK(g_guard_fn(g_guard_ctx, sid, 14u) == 1);

    /* 2) MODE PEEK 查询：回显当前 flag。 */
    g_peek_value = 1;
    make_req(&req, 802u, sid, LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(10u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.kind == RTOS_ADMIN_RES_FINAL && res.rc == 0 && res.flag == 1u);

    /* 3) MODE PEEK 设置：成功改值；入队拒绝非法 flag（仅 0/1）。 */
    make_req(&req, 803u, sid, LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET);
    req.flag = 0u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(20u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.rc == 0 && g_peek_value == 0);
    make_req(&req, 804u, sid, LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET);
    req.flag = 2u;
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);

    /* 4) TEMPPW ADD：入队校验 PIN（6～12 位数字）；成功回填 ref；业务失败透传业务码。 */
    make_req(&req, 805u, sid, LOCK_INTEG_ADMIN_OP_TEMP_ADD);
    memcpy(req.pin, "12345", 5u); /* 5 位：非法 */
    req.expire_sec = 4102444800u;
    req.max_uses = 1u;
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    memcpy(req.pin, "123456", 6u);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(30u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.kind == RTOS_ADMIN_RES_FINAL && res.rc == 0);
    CHECK(strcmp(res.ref, "t0123456789abcdef") == 0);
    CHECK(strcmp(g_last_temp_pin, "123456") == 0);
    g_temp_add_rc = LOCK_PIN_TEMP_ERR_FULL; /* 满 32 项：透传业务码 4 */
    make_req(&req, 806u, sid, LOCK_INTEG_ADMIN_OP_TEMP_ADD);
    memcpy(req.pin, "654321", 6u);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(40u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.rc == LOCK_PIN_TEMP_ERR_FULL);
    g_temp_add_rc = 0;

    /* 5) TEMPPW LIST：回填有效项数量。 */
    g_temp_count = 3u;
    make_req(&req, 807u, sid, LOCK_INTEG_ADMIN_OP_TEMP_LIST);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(50u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.rc == 0 && res.count == 3u);

    /* 6) TEMPPW GET：按索引回填详情；索引越界入队拒绝；不存在透传 -3。 */
    memset(&g_temp_view, 0, sizeof(g_temp_view));
    strcpy(g_temp_view.ref, "tffffffffffffffff");
    g_temp_view.expire_sec = 4102444800u;
    g_temp_view.max_uses = 5u;
    g_temp_view.left = 4u;
    make_req(&req, 808u, sid, LOCK_INTEG_ADMIN_OP_TEMP_GET);
    req.index = 1u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(60u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.rc == 0 && res.expire_sec == 4102444800u && res.max_uses == 5u && res.left == 4u);
    CHECK(strcmp(res.ref, "tffffffffffffffff") == 0);
    make_req(&req, 809u, sid, LOCK_INTEG_ADMIN_OP_TEMP_GET);
    req.index = 32u; /* 越界（0..31）：入队拒绝 */
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    g_temp_get_rc = LOCK_ACCESS_ERR_NOTFOUND;
    make_req(&req, 810u, sid, LOCK_INTEG_ADMIN_OP_TEMP_GET);
    req.index = 0u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(70u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_NOTFOUND);
    g_temp_get_rc = 0;

    /* 7) TEMPPW DEL：入队校验 ref 形态（'t'+16 位小写十六进制）；成功透传并原样传 ref。 */
    make_req(&req, 811u, sid, LOCK_INTEG_ADMIN_OP_TEMP_DEL);
    strcpy(req.ref, "X0123456789abcdef"); /* 首字符非 t */
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    strcpy(req.ref, "t0123456789abcdeZ"); /* 含非十六进制 */
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    strcpy(req.ref, "t0123456789abcdef");
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(80u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.rc == 0 && strcmp(g_last_ref, "t0123456789abcdef") == 0);

    /* 8) TEMPPW CLR：成功清空。 */
    make_req(&req, 812u, sid, LOCK_INTEG_ADMIN_OP_TEMP_CLR);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(90u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.rc == 0 && g_exec_count >= 8u);
}

/* op15 管理员改密：会话守卫 + 入队长度校验 + 串行落盘 + 存储失败透传。 */
static void test_password_set_op15(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;
    uint32_t sid = 0x6006u;
    uint8_t salt[16];
    uint8_t hash[32];
    uint32_t i;

    for (i = 0u; i < 16u; i++) { salt[i] = (uint8_t)(0x20u + i); }
    for (i = 0u; i < 32u; i++) { hash[i] = (uint8_t)(0x40u + i); }

    reset_fakes();
    CHECK(rtos_admin_start() == 0);

    /* 未授权：入队成功但执行 -8，不落盘。 */
    make_req(&req, 901u, sid, LOCK_INTEG_ADMIN_OP_PASSWORD_SET);
    memcpy(req.salt, salt, 16u); req.salt_len = 16u;
    memcpy(req.hash, hash, 32u); req.hash_len = 32u;
    req.iterations = 10000u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(0u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.op == LOCK_INTEG_ADMIN_OP_PASSWORD_SET && res.rc == LOCK_ACCESS_ERR_AUTH);
    CHECK(g_cred_calls == 0);

    /* 授权（含 bit15）：成功串行落盘，摘要透传。 */
    CHECK(rtos_admin_auth_open(sid) == 0);
    CHECK(g_guard_fn(g_guard_ctx, sid, 15u) == 1);
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(10u);
    CHECK(rtos_admin_take_result(&res) == 1);
    CHECK(res.kind == RTOS_ADMIN_RES_FINAL && res.rc == 0);
    CHECK(g_cred_calls == 1 && g_last_cred_iter == 10000u);
    CHECK(memcmp(g_last_cred_salt, salt, 16u) == 0 && memcmp(g_last_cred_hash, hash, 32u) == 0);

    /* 入队长度校验：salt_len/hash_len/iter 非法拒绝。 */
    make_req(&req, 902u, sid, LOCK_INTEG_ADMIN_OP_PASSWORD_SET);
    memcpy(req.salt, salt, 16u); req.salt_len = 15u;
    memcpy(req.hash, hash, 32u); req.hash_len = 32u; req.iterations = 10000u;
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    make_req(&req, 903u, sid, LOCK_INTEG_ADMIN_OP_PASSWORD_SET);
    req.salt_len = 16u; req.hash_len = 31u; req.iterations = 10000u;
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    make_req(&req, 904u, sid, LOCK_INTEG_ADMIN_OP_PASSWORD_SET);
    req.salt_len = 16u; req.hash_len = 32u; req.iterations = 0u;
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);

    /* 存储失败：透传 -5（STORE），不报成功。 */
    make_req(&req, 905u, sid, LOCK_INTEG_ADMIN_OP_PASSWORD_SET);
    memcpy(req.salt, salt, 16u); req.salt_len = 16u;
    memcpy(req.hash, hash, 32u); req.hash_len = 32u; req.iterations = 10000u;
    g_cred_store_rc = LOCK_ACCESS_ERR_STORE;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(20u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == LOCK_ACCESS_ERR_STORE);
}

/* ---------------- v0.6.0 人员管理 op16..25 替身 ---------------- */
static int g_people_rc;
static uint8_t g_people_calls;
static uint8_t g_people_op;
static uint32_t g_people_user;
static uint32_t g_people_after;
static uint16_t g_people_page;
static uint8_t g_people_uid[10];
static uint8_t g_people_uid_len;
static int g_people_enabled;
static char g_people_name[RTOS_ADMIN_NAME_CAP];

static int people_fake_ret(uint8_t op)
{
    g_people_calls++;
    g_people_op = op;
    return g_people_rc;
}

int lock_integ_admin_user_add(uint32_t session_id, uint32_t user_id, const char *name)
{
    (void)session_id;
    g_people_user = user_id;
    memset(g_people_name, 0, sizeof(g_people_name));
    if (name != NULL) { strncpy(g_people_name, name, sizeof(g_people_name) - 1u); }
    return people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_USER_ADD);
}

int lock_integ_admin_user_count(uint32_t session_id, uint16_t *count)
{
    int rc;
    (void)session_id;
    rc = people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_USER_LIST);
    if ((rc == 0) && (count != NULL)) { *count = 3u; }
    return rc;
}

int lock_integ_admin_user_get(uint32_t session_id, uint32_t user_id, char *name_out, uint32_t cap)
{
    int rc;
    (void)session_id;
    g_people_user = user_id;
    rc = people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_USER_GET);
    if ((rc == 0) && (name_out != NULL) && (cap > 0u))
    {
        strncpy(name_out, "张三", cap - 1u);
        name_out[cap - 1u] = '\0';
    }
    return rc;
}

int lock_integ_admin_user_next(uint32_t session_id, uint32_t after_user_id,
                               uint32_t *out_user_id, char *name_out, uint32_t cap,
                               int *out_enabled)
{
    int rc;
    (void)session_id;
    g_people_after = after_user_id;
    rc = people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_USER_NEXT);
    if ((rc == 0) && (out_user_id != NULL) && (name_out != NULL) && (cap > 0u) &&
        (out_enabled != NULL))
    {
        if (after_user_id < 101u)
        {
            *out_user_id = 101u;
            *out_enabled = 0;
            strncpy(name_out, "李四", cap - 1u);
            name_out[cap - 1u] = '\0';
        }
        else
        {
            *out_user_id = 0u;
            *out_enabled = 0;
            name_out[0] = '\0';
        }
    }
    return rc;
}

int lock_integ_admin_user_rename(uint32_t session_id, uint32_t user_id, const char *name)
{
    (void)session_id;
    g_people_user = user_id;
    memset(g_people_name, 0, sizeof(g_people_name));
    if (name != NULL) { strncpy(g_people_name, name, sizeof(g_people_name) - 1u); }
    return people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_USER_RENAME);
}

int lock_integ_admin_user_set_enabled(uint32_t session_id, uint32_t user_id, int enabled)
{
    (void)session_id;
    g_people_user = user_id;
    g_people_enabled = enabled;
    return people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_USER_SET_ENABLED);
}

int lock_integ_admin_user_delete(uint32_t session_id, uint32_t user_id)
{
    (void)session_id;
    g_people_user = user_id;
    return people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_USER_DEL);
}

int lock_integ_admin_card_bind(uint32_t session_id, const uint8_t *uid, uint8_t uid_len,
                               uint32_t user_id)
{
    (void)session_id;
    g_people_user = user_id;
    memcpy(g_people_uid, uid, sizeof(g_people_uid));
    g_people_uid_len = uid_len;
    return people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_CARDBIND);
}

int lock_integ_admin_fp_bind(uint32_t session_id, uint16_t page, uint32_t user_id)
{
    (void)session_id;
    g_people_user = user_id;
    g_people_page = page;
    return people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_FPBIND);
}

int lock_integ_admin_pin_bind(uint32_t session_id, uint32_t user_id)
{
    (void)session_id;
    g_people_user = user_id;
    return people_fake_ret((uint8_t)LOCK_INTEG_ADMIN_OP_PINBIND);
}

static void test_people_admin_ops(void)
{
    rtos_admin_req_t req;
    rtos_admin_result_t res;
    uint8_t uid[4] = { 0x1Au, 0x2Bu, 0x3Cu, 0x4Du };

    reset_fakes();
    g_people_rc = 0;
    g_people_calls = 0u;
    memset(&req, 0, sizeof(req));
    /* 姓名超过 96 字节或空，submit 直接拒绝入队，不执行。 */
    req.session_id = 7u;
    req.op = (uint8_t)LOCK_INTEG_ADMIN_OP_USER_ADD;
    req.user_id = 100u;
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    memset(req.name, 'a', 97);
    CHECK(rtos_admin_submit(&req) == RTOS_ADMIN_LINK_ERR_ARG);
    memset(req.name, 0, sizeof(req.name));
    strcpy(req.name, "张 三-1_a.b");
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(10u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == 0);
    CHECK((res.op == (uint8_t)LOCK_INTEG_ADMIN_OP_USER_ADD) && (g_people_op == res.op));
    CHECK((res.user_id == 0u) && (g_people_user == 100u) && (strcmp(g_people_name, "张 三-1_a.b") == 0));

    /* USER LIST → count=3 */
    memset(&req, 0, sizeof(req));
    req.session_id = 7u;
    req.op = (uint8_t)LOCK_INTEG_ADMIN_OP_USER_LIST;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(20u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == 0 && res.count == 3u);

    /* USER {id} → name */
    memset(&req, 0, sizeof(req));
    req.session_id = 7u;
    req.op = (uint8_t)LOCK_INTEG_ADMIN_OP_USER_GET;
    req.user_id = 100u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(30u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == 0 && strcmp(res.name, "张三") == 0);

    /* USER NEXT：游标透传，结果 found/userId/enabled/name；末尾 found=0 */
    memset(&req, 0, sizeof(req));
    req.session_id = 7u;
    req.op = (uint8_t)LOCK_INTEG_ADMIN_OP_USER_NEXT;
    req.after_user_id = 100u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(40u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == 0 && res.found == 1u);
    CHECK((g_people_after == 100u) && (res.user_id == 101u) && (res.enabled == 0u));
    CHECK(strcmp(res.name, "李四") == 0);
    req.after_user_id = 101u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(50u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == 0 && res.found == 0u && res.user_id == 0u);

    /* SET_ENABLED 透传 flag */
    memset(&req, 0, sizeof(req));
    req.session_id = 7u;
    req.op = (uint8_t)LOCK_INTEG_ADMIN_OP_USER_SET_ENABLED;
    req.user_id = 100u;
    req.flag = 0u;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(60u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == 0 && g_people_enabled == 0);

    /* CARDBIND / FPBIND / PINBIND 透传（userId=0 表示显式 null 解绑） */
    memset(&req, 0, sizeof(req));
    req.session_id = 7u;
    req.op = (uint8_t)LOCK_INTEG_ADMIN_OP_CARDBIND;
    memcpy(req.uid, uid, sizeof(uid));
    req.uid_len = 4u;
    req.user_id = 0u;
    g_people_rc = (int)LOCK_ACCESS_ERR_CARD_NF;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(70u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == (int)LOCK_ACCESS_ERR_CARD_NF);
    CHECK((g_people_user == 0u) && (g_people_uid_len == 4u));
    memset(&req, 0, sizeof(req));
    req.session_id = 7u;
    req.op = (uint8_t)LOCK_INTEG_ADMIN_OP_FPBIND;
    req.page = 3u;
    req.user_id = 100u;
    g_people_rc = (int)LOCK_ACCESS_ERR_CONFLICT;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(80u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == (int)LOCK_ACCESS_ERR_CONFLICT && g_people_page == 3u);
    CHECK(rtos_admin_rc_to_code(res.op, res.rc) == 10);
    memset(&req, 0, sizeof(req));
    req.session_id = 7u;
    req.op = (uint8_t)LOCK_INTEG_ADMIN_OP_PINBIND;
    req.user_id = 0u;
    g_people_rc = (int)LOCK_ACCESS_ERR_NOTFOUND;
    CHECK(rtos_admin_submit(&req) == 0);
    rtos_admin_input_poll(90u);
    CHECK(rtos_admin_take_result(&res) == 1 && res.rc == (int)LOCK_ACCESS_ERR_NOTFOUND);
    CHECK(rtos_admin_rc_to_code(res.op, res.rc) == 13);

    /* 错误码映射边界：FP_NF→5，FULL(人员)→13，ARG→7，AUTH→8，STORE→14 */
    CHECK(rtos_admin_rc_to_code((uint8_t)LOCK_INTEG_ADMIN_OP_FPBIND,
                                (int)LOCK_ACCESS_ERR_FP_NF) == 5u);
    CHECK(rtos_admin_rc_to_code((uint8_t)LOCK_INTEG_ADMIN_OP_USER_ADD,
                                (int)LOCK_ACCESS_ERR_FULL) == 13u);
    CHECK(rtos_admin_rc_to_code((uint8_t)LOCK_INTEG_ADMIN_OP_USER_RENAME,
                                (int)LOCK_ACCESS_ERR_ARG) == 7u);
    CHECK(rtos_admin_rc_to_code((uint8_t)LOCK_INTEG_ADMIN_OP_USER_DEL,
                                (int)LOCK_ACCESS_ERR_CONFLICT) == 10u);
    CHECK(rtos_admin_rc_to_code((uint8_t)LOCK_INTEG_ADMIN_OP_PINBIND,
                                (int)LOCK_ACCESS_ERR_STORE) == 14u);
    CHECK(rtos_admin_rc_to_code((uint8_t)LOCK_INTEG_ADMIN_OP_USER_LIST,
                                (int)LOCK_ACCESS_ERR_AUTH) == 8u);
    CHECK(rtos_admin_rc_to_code((uint8_t)LOCK_INTEG_ADMIN_OP_CARDBIND,
                                (int)LOCK_ACCESS_ERR_NOTFOUND) == 13u);
    CHECK(rtos_admin_rc_to_code((uint8_t)LOCK_INTEG_ADMIN_OP_CARDBIND,
                                (int)LOCK_ACCESS_ERR_CARD_NF) == 4u);
}

int main(void)
{
    test_unauthorized_and_guard();
    test_store_errors();
    test_async_terminal_only();
    test_serial_and_queue();
    test_session_close_cancels_in_input();
    test_remote_unlock_op7();
    test_temp_mode_admin();
    test_password_set_op15();
    test_rc_to_code();
    test_people_admin_ops();
    printf("test_rtos_admin: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
