/*
 * test_net_board_people.c — v0.6.0 人员管理协议层（USER / CARDBIND / FPBIND / PINBIND）白盒单测。
 *
 * 以只读方式 #include 真实 net_board.c，用假 admin 通道验证：
 *   1) docs/04 §3.1 的 JSON 键序/类型/null 语义校验（0、字符串、空串、缺字段不能代替 null）；
 *   2) 24 个汉字（72 B）与 24 个最宽码点（96 B）姓名可完整透传，不截断；>96 B 参数错 7；
 *   3) USER ADD/LIST/{id}/NEXT/RENAME/SET_ENABLED/DEL 与绑定改绑/显式解绑的请求透传；
 *   4) 应答编码：{}、{"value":"..."}、{"userId":..,"name":"..","enabled":..}、末尾 {}；
 *   5) 错误码映射 4/5/7/8/10/13/14 与未登录 8；重复序号幂等回放/冲突 10。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "../../src/app/net_board.c"

static int g_checks;
static int g_failures;
#define CHECK(c) do { \
    g_checks++; \
    if (!(c)) { g_failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
} while (0)

typedef struct
{
    char out[8192];
    size_t out_len;
    int submit_calls;
    int submit_rc;
    net_board_admin_req_t last_req;
    net_board_admin_result_t res;
    int res_ready;
    /* 默认结果参数（由用例配置） */
    int32_t rc;
    uint16_t count;
    uint32_t user_id;
    uint8_t found;
    uint8_t enabled;
    char name[NET_BOARD_NAME_CAP];
} fake_t;

static int op_write(void *u, const uint8_t *data, size_t len)
{
    fake_t *f = (fake_t *)u;
    if ((f->out_len + len) >= sizeof(f->out)) { return -1; }
    memcpy(f->out + f->out_len, data, len);
    f->out_len += len;
    f->out[f->out_len] = '\0';
    return (int)len;
}

static int op_admin_submit(void *u, const net_board_admin_req_t *req)
{
    fake_t *f = (fake_t *)u;
    f->submit_calls++;
    f->last_req = *req;
    if (f->submit_rc != 0) { return f->submit_rc; }
    memset(&f->res, 0, sizeof(f->res));
    f->res.req_id = req->req_id;
    f->res.op = req->op;
    f->res.kind = NET_BOARD_RES_FINAL;
    f->res.rc = f->rc;
    f->res.count = f->count;
    f->res.user_id = f->user_id;
    f->res.found = f->found;
    f->res.enabled = f->enabled;
    memcpy(f->res.name, f->name, sizeof(f->res.name));
    f->res_ready = 1;
    return 0;
}

static int op_admin_poll(void *u, net_board_admin_result_t *res)
{
    fake_t *f = (fake_t *)u;
    if (f->res_ready == 0) { return 0; }
    *res = f->res;
    f->res_ready = 0;
    return 1;
}

static uint32_t g_now;

static void reset_capture(fake_t *f)
{
    f->out_len = 0u;
    f->out[0] = '\0';
    f->submit_calls = 0;
    f->res_ready = 0;
    memset(&f->last_req, 0, sizeof(f->last_req));
}

static void setup(net_board_t *nb, net_board_ops_t *ops, fake_t *f, uint32_t admin_at)
{
    memset(f, 0, sizeof(*f));
    memset(ops, 0, sizeof(*ops));
    ops->user = f;
    ops->write = op_write;
    ops->admin_submit = op_admin_submit;
    ops->admin_poll = op_admin_poll;
    CHECK(net_board_init(nb, "lock-net-01", "0.6.0-mcu", ops) == 0);
    nb->hello_done = 1u;
    nb->stat_sent = 1u;
    nb->synced = 1u;
    nb->admin_session = 1u;
    nb->admin_at_ms = admin_at;
    g_now = admin_at;
}

/* 喂一帧并取走本次输出；admin 会话时间不断续活。 */
static const char *feed(net_board_t *nb, fake_t *f, const char *json)
{
    char line[1024];
    size_t n;

    reset_capture(f);
    n = strlen(json);
    CHECK(n < sizeof(line) - 2u);
    line[0] = 0x1E;
    memcpy(line + 1, json, n);
    line[n + 1u] = '\n';
    /* 保持会话有效（测试用时间不推进超过 SESSION）。 */
    nb->admin_at_ms = g_now;
    net_board_feed(nb, (const uint8_t *)line, n + 2u, g_now);
    net_board_loop(nb, g_now);
    g_now += 10u;
    return f->out;
}

static void expect_error(const char *out, uint16_t seq, const char *op, unsigned code, int line)
{
    char exp[256];

    snprintf(exp, sizeof(exp), "\x1e{\"v\":6,\"id\":%u,\"kind\":\"error\",\"op\":\"%s\","
             "\"payload\":{\"code\":%u}}\n", (unsigned)seq, op, code);
    if (strcmp(out, exp) != 0)
    {
        g_failures++;
        printf("FAIL line %d\n  exp: %s  got: %s\n", line, exp, out);
    }
    g_checks++;
}

static void expect_reply(const char *out, uint16_t seq, const char *op,
                         const char *payload, int line)
{
    char exp[1024];

    snprintf(exp, sizeof(exp), "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"%s\","
             "\"payload\":%s}\n", (unsigned)seq, op, payload);
    if (strcmp(out, exp) != 0)
    {
        g_failures++;
        printf("FAIL line %d\n  exp: %s  got: %s\n", line, exp, out);
    }
    g_checks++;
}

/* 构造完整帧：{"v":6,"id":N,"kind":"request","op":"X","payload":P}。 */
static const char *frame(net_board_t *nb, fake_t *f, uint16_t seq, const char *op,
                         const char *payload)
{
    char j[1024];
    snprintf(j, sizeof(j), "{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"%s\",\"payload\":%s}",
             (unsigned)seq, op, payload);
    return feed(nb, f, j);
}

int main(void)
{
    net_board_t nb;
    net_board_ops_t ops;
    fake_t f;
    const char *out;
    char name72[73];   /* 24 个汉字（3 B × 24 = 72 B） */
    char name96[97];   /* 24 个 4 字节码点（4 B × 24 = 96 B） */
    char payload[600];
    int i;

    for (i = 0; i < 24; i++)
    {
        name72[i * 3 + 0] = (char)0xE5;
        name72[i * 3 + 1] = (char)0xBC;
        name72[i * 3 + 2] = (char)0xA0; /* "张" */
    }
    name72[72] = '\0';
    for (i = 0; i < 24; i++)
    {
        name96[i * 4 + 0] = (char)0xF0;
        name96[i * 4 + 1] = (char)0xA0;
        name96[i * 4 + 2] = (char)0xAE;
        name96[i * 4 + 3] = (char)0xB7; /* U+20BB7 */
    }
    name96[96] = '\0';

    setup(&nb, &ops, &f, 1000u);

    /* ---- 1. USER ADD 基础与 24 汉字 / 96 字节姓名 ---- */
    out = frame(&nb, &f, 1u, "USER", "{\"action\":\"ADD\",\"userId\":100,\"name\":\"张三\"}");
    CHECK(f.submit_calls == 1);
    CHECK(f.last_req.op == NET_BOARD_OP_USER_ADD);
    CHECK(f.last_req.user_id == 100u);
    CHECK(strcmp(f.last_req.name, "张三") == 0);
    expect_reply(out, 1u, "USER", "{}", __LINE__);

    snprintf(payload, sizeof(payload),
             "{\"action\":\"ADD\",\"userId\":101,\"name\":\"%s\"}", name72);
    out = frame(&nb, &f, 2u, "USER", payload);
    CHECK(f.submit_calls == 1);
    CHECK(f.last_req.op == NET_BOARD_OP_USER_ADD);
    CHECK(memcmp(f.last_req.name, name72, 73u) == 0);
    expect_reply(out, 2u, "USER", "{}", __LINE__);

    snprintf(payload, sizeof(payload),
             "{\"action\":\"ADD\",\"userId\":102,\"name\":\"%s\"}", name96);
    out = frame(&nb, &f, 3u, "USER", payload);
    CHECK(f.submit_calls == 1);
    CHECK(f.last_req.op == NET_BOARD_OP_USER_ADD);
    CHECK(memcmp(f.last_req.name, name96, 97u) == 0);
    expect_reply(out, 3u, "USER", "{}", __LINE__);

    /* 25 个汉字 = 75 B 超过 24 码点：解析层放行，lock_access 复核拒绝 → 设备 rc=-1 → 7 */
    {
        char n75[76];
        for (i = 0; i < 25; i++)
        {
            n75[i * 3 + 0] = (char)0xE5;
            n75[i * 3 + 1] = (char)0xBC;
            n75[i * 3 + 2] = (char)0xA0;
        }
        n75[75] = '\0';
        snprintf(payload, sizeof(payload),
                 "{\"action\":\"ADD\",\"userId\":103,\"name\":\"%s\"}", n75);
        f.rc = -1;
        out = frame(&nb, &f, 4u, "USER", payload);
        CHECK(f.submit_calls == 1);
        expect_error(out, 4u, "USER", 7u, __LINE__);
        f.rc = 0;
    }

    /* ---- 2. USER ADD 参数非法：7、不入队 ---- */
    f.rc = 0;
    out = frame(&nb, &f, 5u, "USER", "{\"action\":\"ADD\",\"userId\":0,\"name\":\"张三\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 5u, "USER", 7u, __LINE__);

    /* userId 为字符串会形成 3 个字符串字段，解析层按结构非法直接丢弃（不执行、不回显）。 */
    out = frame(&nb, &f, 6u, "USER", "{\"action\":\"ADD\",\"userId\":\"100\",\"name\":\"张三\"}");
    CHECK(f.submit_calls == 0);
    CHECK(out[0] == '\0');
    CHECK(nb.stat_invalid >= 1u);

    out = frame(&nb, &f, 7u, "USER", "{\"action\":\"ADD\",\"userId\":100,\"name\":\"\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 7u, "USER", 7u, __LINE__);

    out = frame(&nb, &f, 8u, "USER", "{\"action\":\"ADD\",\"userId\":100}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 8u, "USER", 7u, __LINE__);

    out = frame(&nb, &f, 9u, "USER", "{\"action\":\"BOGUS\",\"userId\":100}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 9u, "USER", 7u, __LINE__);

    /* ---- 3. USER LIST / {userId} / NEXT ---- */
    f.count = 3u;
    out = frame(&nb, &f, 10u, "USER", "{\"action\":\"LIST\"}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_USER_LIST);
    expect_reply(out, 10u, "USER", "{\"value\":\"3\"}", __LINE__);

    strcpy(f.name, "张三");
    out = frame(&nb, &f, 11u, "USER", "{\"userId\":100}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_USER_GET && f.last_req.user_id == 100u);
    expect_reply(out, 11u, "USER", "{\"value\":\"张三\"}", __LINE__);

    f.rc = -3;
    out = frame(&nb, &f, 12u, "USER", "{\"userId\":999}");
    CHECK(f.submit_calls == 1);
    expect_error(out, 12u, "USER", 13u, __LINE__);
    f.rc = 0;

    f.found = 1u;
    f.user_id = 101u;
    f.enabled = 0u;
    strcpy(f.name, "李四");
    out = frame(&nb, &f, 13u, "USER", "{\"action\":\"NEXT\"}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_USER_NEXT &&
          f.last_req.after_user_id == 0u);
    expect_reply(out, 13u, "USER",
                 "{\"userId\":101,\"name\":\"李四\",\"enabled\":false}", __LINE__);

    out = frame(&nb, &f, 14u, "USER", "{\"action\":\"NEXT\",\"afterUserId\":101}");
    CHECK(f.submit_calls == 1 && f.last_req.after_user_id == 101u);
    expect_reply(out, 14u, "USER", "{\"userId\":101,\"name\":\"李四\",\"enabled\":false}",
                 __LINE__);

    f.found = 0u;
    f.user_id = 0u;
    f.enabled = 1u;
    strcpy(f.name, "残留");
    out = frame(&nb, &f, 15u, "USER", "{\"action\":\"NEXT\",\"afterUserId\":4294967295}");
    CHECK(f.submit_calls == 1 && f.last_req.after_user_id == 4294967295u);
    expect_reply(out, 15u, "USER", "{}", __LINE__);

    out = frame(&nb, &f, 16u, "USER", "{\"action\":\"NEXT\",\"afterUserId\":0}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 16u, "USER", 7u, __LINE__);

    /* NEXT 结果中 96 字节姓名 + 大编号编码完整 */
    f.found = 1u;
    f.user_id = 4294967295u;
    f.enabled = 1u;
    memcpy(f.name, name96, 97u);
    out = frame(&nb, &f, 17u, "USER", "{\"action\":\"NEXT\",\"afterUserId\":1}");
    CHECK(strstr(out, "{\"userId\":4294967295,\"name\":\"") != NULL);
    CHECK(strstr(out, name96) != NULL);
    CHECK(strstr(out, "\",\"enabled\":true}}") != NULL);

    /* ---- 4. RENAME / SET_ENABLED / DEL ---- */
    f.found = 0u;
    f.rc = 0;
    out = frame(&nb, &f, 18u, "USER", "{\"action\":\"RENAME\",\"userId\":100,\"name\":\"新名字\"}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_USER_RENAME &&
          f.last_req.user_id == 100u && strcmp(f.last_req.name, "新名字") == 0);
    expect_reply(out, 18u, "USER", "{}", __LINE__);

    f.rc = -3;
    out = frame(&nb, &f, 19u, "USER", "{\"action\":\"RENAME\",\"userId\":999,\"name\":\"新名字\"}");
    expect_error(out, 19u, "USER", 13u, __LINE__);
    f.rc = 0;

    out = frame(&nb, &f, 20u, "USER", "{\"action\":\"SET_ENABLED\",\"userId\":100,\"enabled\":false}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_USER_SET_ENABLED &&
          f.last_req.user_id == 100u && f.last_req.flag == 0u);
    expect_reply(out, 20u, "USER", "{}", __LINE__);

    out = frame(&nb, &f, 21u, "USER", "{\"action\":\"SET_ENABLED\",\"userId\":100,\"enabled\":true}");
    CHECK(f.submit_calls == 1 && f.last_req.flag == 1u);
    expect_reply(out, 21u, "USER", "{}", __LINE__);

    f.submit_calls = 0;
    out = frame(&nb, &f, 22u, "USER", "{\"action\":\"SET_ENABLED\",\"userId\":100,\"enabled\":\"false\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 22u, "USER", 7u, __LINE__);

    /* 停用人员 DEL 被设备拒绝（-4）→ 10 */
    f.rc = -4;
    out = frame(&nb, &f, 23u, "USER", "{\"action\":\"DEL\",\"userId\":100}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_USER_DEL);
    expect_error(out, 23u, "USER", 10u, __LINE__);
    f.rc = 0;

    out = frame(&nb, &f, 24u, "USER", "{\"action\":\"DEL\",\"userId\":101}");
    expect_reply(out, 24u, "USER", "{}", __LINE__);

    /* 存储失败 -5 → 14 */
    f.rc = -5;
    out = frame(&nb, &f, 25u, "USER", "{\"action\":\"RENAME\",\"userId\":101,\"name\":\"甲\"}");
    expect_error(out, 25u, "USER", 14u, __LINE__);
    f.rc = 0;

    /* ---- 5. CARDBIND：整数/显式 null；字符串、0、缺字段、空串 → 7 ---- */
    out = frame(&nb, &f, 26u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":100}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_CARDBIND &&
          f.last_req.uid_len == 4u && f.last_req.uid[0] == 0x1Au &&
          f.last_req.uid[3] == 0x4Du && f.last_req.user_id == 100u);
    expect_reply(out, 26u, "CARDBIND", "{}", __LINE__);

    out = frame(&nb, &f, 27u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":null}");
    CHECK(f.submit_calls == 1 && f.last_req.user_id == 0u);
    expect_reply(out, 27u, "CARDBIND", "{}", __LINE__);

    f.submit_calls = 0;
    out = frame(&nb, &f, 28u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":\"100\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 28u, "CARDBIND", 7u, __LINE__);

    out = frame(&nb, &f, 29u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":0}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 29u, "CARDBIND", 7u, __LINE__);

    out = frame(&nb, &f, 30u, "CARDBIND", "{\"uid\":\"1A2B3C4D\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 30u, "CARDBIND", 7u, __LINE__);

    out = frame(&nb, &f, 31u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":\"\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 31u, "CARDBIND", 7u, __LINE__);

    /* 卡不存在 -10 → 4；停用人员保护 -4 → 10；人员不存在 -3 → 13 */
    f.rc = -10;
    out = frame(&nb, &f, 32u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":100}");
    expect_error(out, 32u, "CARDBIND", 4u, __LINE__);
    f.rc = -4;
    out = frame(&nb, &f, 33u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":null}");
    expect_error(out, 33u, "CARDBIND", 10u, __LINE__);
    f.rc = -3;
    out = frame(&nb, &f, 34u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":100}");
    expect_error(out, 34u, "CARDBIND", 13u, __LINE__);
    f.rc = 0;

    /* ---- 6. FPBIND ---- */
    out = frame(&nb, &f, 35u, "FPBIND", "{\"page\":3,\"userId\":101}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_FPBIND &&
          f.last_req.page == 3u && f.last_req.user_id == 101u);
    expect_reply(out, 35u, "FPBIND", "{}", __LINE__);

    out = frame(&nb, &f, 36u, "FPBIND", "{\"page\":3,\"userId\":null}");
    CHECK(f.submit_calls == 1 && f.last_req.user_id == 0u);
    expect_reply(out, 36u, "FPBIND", "{}", __LINE__);

    f.submit_calls = 0;
    out = frame(&nb, &f, 37u, "FPBIND", "{\"page\":3,\"userId\":0}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 37u, "FPBIND", 7u, __LINE__);

    out = frame(&nb, &f, 38u, "FPBIND", "{\"page\":3,\"userId\":\"101\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 38u, "FPBIND", 7u, __LINE__);

    out = frame(&nb, &f, 39u, "FPBIND", "{\"page\":1000,\"userId\":101}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 39u, "FPBIND", 7u, __LINE__);

    f.rc = -11;
    out = frame(&nb, &f, 40u, "FPBIND", "{\"page\":3,\"userId\":null}");
    expect_error(out, 40u, "FPBIND", 5u, __LINE__);
    f.rc = -4;
    out = frame(&nb, &f, 41u, "FPBIND", "{\"page\":3,\"userId\":null}");
    expect_error(out, 41u, "FPBIND", 10u, __LINE__);
    f.rc = 0;

    /* ---- 7. PINBIND ---- */
    out = frame(&nb, &f, 42u, "PINBIND", "{\"userId\":100}");
    CHECK(f.submit_calls == 1 && f.last_req.op == NET_BOARD_OP_PINBIND &&
          f.last_req.user_id == 100u);
    expect_reply(out, 42u, "PINBIND", "{}", __LINE__);

    out = frame(&nb, &f, 43u, "PINBIND", "{\"userId\":null}");
    CHECK(f.submit_calls == 1 && f.last_req.user_id == 0u);
    expect_reply(out, 43u, "PINBIND", "{}", __LINE__);

    f.submit_calls = 0;
    out = frame(&nb, &f, 44u, "PINBIND", "{\"userId\":0}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 44u, "PINBIND", 7u, __LINE__);

    out = frame(&nb, &f, 45u, "PINBIND", "{}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 45u, "PINBIND", 7u, __LINE__);

    f.rc = -4;
    out = frame(&nb, &f, 46u, "PINBIND", "{\"userId\":null}");
    expect_error(out, 46u, "PINBIND", 10u, __LINE__);
    f.rc = 0;

    /* ---- 8. 未登录：合法参数 → 8，且不入队 ---- */
    nb.admin_session = 0u;
    out = frame(&nb, &f, 47u, "USER", "{\"action\":\"LIST\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 47u, "USER", 8u, __LINE__);
    out = frame(&nb, &f, 48u, "CARDBIND", "{\"uid\":\"1A2B3C4D\",\"userId\":null}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 48u, "CARDBIND", 8u, __LINE__);
    /* 未登录 + 非法参数 → 仍是 8（先鉴权） */
    out = frame(&nb, &f, 49u, "USER", "{\"action\":\"ADD\",\"userId\":0,\"name\":\"甲\"}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 49u, "USER", 8u, __LINE__);
    nb.admin_session = 1u;

    /* ---- 9. 重复序号：同帧回放缓存，不同帧回冲突 10 ---- */
    strcpy(f.name, "张三");
    out = frame(&nb, &f, 50u, "USER", "{\"userId\":250}");
    CHECK(f.submit_calls == 1);
    expect_reply(out, 50u, "USER", "{\"value\":\"张三\"}", __LINE__);
    out = frame(&nb, &f, 50u, "USER", "{\"userId\":250}");
    CHECK(f.submit_calls == 0);
    expect_reply(out, 50u, "USER", "{\"value\":\"张三\"}", __LINE__);
    out = frame(&nb, &f, 50u, "USER", "{\"userId\":251}");
    CHECK(f.submit_calls == 0);
    expect_error(out, 50u, "USER", 10u, __LINE__);

    /* ---- 10. submit 拒绝（-1 → 7 / -2 → 1） ---- */
    f.submit_rc = -1;
    out = frame(&nb, &f, 51u, "USER", "{\"action\":\"LIST\"}");
    expect_error(out, 51u, "USER", 7u, __LINE__);
    f.submit_rc = -2;
    out = frame(&nb, &f, 52u, "USER", "{\"action\":\"LIST\"}");
    expect_error(out, 52u, "USER", 1u, __LINE__);
    f.submit_rc = 0;

    printf("test_net_board_people: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
