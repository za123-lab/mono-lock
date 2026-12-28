/* test_net_board.c —— net_board v6 会话引擎主机单测（仅本轮新增协议/会话逻辑）。 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "net_board.h"

typedef struct
{
    char out[16384];
    size_t out_len;

    uint8_t state;
    uint16_t cards;
    uint16_t fps;

    const char *pw;
    int session_open_count;
    int session_close_count;
    uint32_t last_sid;
    uint32_t last_mask;

    int submit_rc;
    int submit_count;
    net_board_admin_req_t last_req;
    int poll_has;
    net_board_admin_result_t poll_res;
    int cancel_count;

    net_board_event_t events[4];
    uint8_t event_count;
    uint64_t next_event_id;

    uint32_t time_set_val;
    int time_set_count;
    uint64_t unix_ms;
    uint8_t trusted;

    uint8_t lock_fails;
    uint32_t lock_until;
    int lockout_save_count;

    int stat_calls;
} fake_t;

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

static void out_reset(fake_t *f)
{
    f->out_len = 0u;
    f->out[0] = '\0';
}

static void expect_out(fake_t *f, const char *expected, int line)
{
    if ((f->out_len != strlen(expected)) || (memcmp(f->out, expected, f->out_len) != 0))
    {
        printf("FAIL line %d\n  expected: %s\n  actual  : %s\n", line, expected, f->out);
        fails++;
    }
    out_reset(f);
}

#define EXPECT(f, s) expect_out((f), (s), __LINE__)

static void expect_has(fake_t *f, const char *needle, int line)
{
    if (strstr(f->out, needle) == NULL)
    {
        printf("FAIL line %d: missing [%s] in [%s]\n", line, needle, f->out);
        fails++;
    }
    out_reset(f);
}

#define HAS(f, s) expect_has((f), (s), __LINE__)

static int op_stat(void *u, uint8_t *state, uint16_t *cards, uint16_t *fps)
{
    fake_t *f = (fake_t *)u;
    f->stat_calls++;
    *state = f->state;
    *cards = f->cards;
    *fps = f->fps;
    return 0;
}
static int op_pw_verify(void *u, const char *pw, size_t len)
{
    fake_t *f = (fake_t *)u;
    if ((strlen(f->pw) == len) && (memcmp(f->pw, pw, len) == 0)) return 1;
    return 0;
}
static int op_lock_load(void *u, uint8_t *fails_out, uint32_t *until)
{
    fake_t *f = (fake_t *)u;
    *fails_out = f->lock_fails;
    *until = f->lock_until;
    return 0;
}
static int op_lock_save(void *u, uint8_t fails_in, uint32_t until)
{
    fake_t *f = (fake_t *)u;
    f->lock_fails = fails_in;
    f->lock_until = until;
    f->lockout_save_count++;
    return 0;
}
static int op_sess_open(void *u, uint32_t sid, uint32_t mask)
{
    fake_t *f = (fake_t *)u;
    f->session_open_count++;
    f->last_sid = sid;
    f->last_mask = mask;
    return 0;
}
static void op_sess_close(void *u, uint32_t sid)
{
    fake_t *f = (fake_t *)u;
    (void)sid;
    f->session_close_count++;
}
static int op_submit(void *u, const net_board_admin_req_t *req)
{
    fake_t *f = (fake_t *)u;
    f->submit_count++;
    f->last_req = *req;
    return f->submit_rc;
}
static int op_poll(void *u, net_board_admin_result_t *res)
{
    fake_t *f = (fake_t *)u;
    if (!f->poll_has) return 0;
    *res = f->poll_res;
    f->poll_has = 0;
    return 1;
}
static void op_cancel(void *u)
{
    fake_t *f = (fake_t *)u;
    f->cancel_count++;
}
static int op_sync_plan(void *u, uint64_t after, uint32_t *count, int *conflict)
{
    fake_t *f = (fake_t *)u;
    uint32_t n = 0u;
    uint8_t i;
    *conflict = 0;
    for (i = 0u; i < f->event_count; i++)
    {
        if ((after == 0u) || (f->events[i].id > after)) n++;
    }
    *count = n;
    return 0;
}
static int op_sync_next(void *u, uint64_t after, uint32_t *idx, net_board_event_t *ev)
{
    fake_t *f = (fake_t *)u;
    uint32_t i;
    for (i = *idx; i < (uint32_t)f->event_count; i++)
    {
        if ((after == 0u) || (f->events[i].id > after))
        {
            *ev = f->events[i];
            *idx = i + 1u;
            return 1;
        }
    }
    return 0;
}
static int op_event_reserve(void *u, uint64_t *id)
{
    fake_t *f = (fake_t *)u;
    f->next_event_id++;
    *id = f->next_event_id;
    return 0;
}
static int op_time_set(void *u, uint32_t sec)
{
    fake_t *f = (fake_t *)u;
    f->time_set_val = sec;
    f->time_set_count++;
    return 0;
}
static uint64_t op_utc_ms(void *u, uint8_t *trusted)
{
    fake_t *f = (fake_t *)u;
    *trusted = f->trusted;
    return f->unix_ms;
}
static int op_write(void *u, const uint8_t *data, size_t len)
{
    fake_t *f = (fake_t *)u;
    if (f->out_len + len >= sizeof(f->out)) return -1;
    memcpy(f->out + f->out_len, data, len);
    f->out_len += len;
    f->out[f->out_len] = '\0';
    return (int)len;
}

static void feed(net_board_t *nb, fake_t *f, const char *line, uint32_t now)
{
    (void)f;
    net_board_feed(nb, (const uint8_t *)line, strlen(line), now);
    net_board_loop(nb, now);
}

static int op_list(void *u, int fp, int cursor, lock_credential_page_t *rows)
{
    unsigned j;
    (void)u;
    memset(rows, 0, sizeof(*rows));
    if (fp)
    {
        if (cursor < 999) { rows->count = 1u; rows->items[0].page = 999u; }
        return 0;
    }
    if (cursor > 0) { return 0; }
    rows->count = 32u;
    for (j = 0u; j < 32u; j++)
    {
        rows->items[j].uid_len = 10u;
        rows->items[j].uid[0] = (uint8_t)j;
        rows->items[j].user_id = 0xffffffffu;
    }
    return 0;
}

static void setup(fake_t *f, net_board_ops_t *ops)
{
    memset(f, 0, sizeof(*f));
    f->state = 0u;
    f->cards = 2u;
    f->fps = 1u;
    f->pw = "good-password-12345";
    f->trusted = 1u;
    f->unix_ms = 1798296000000ULL;
    f->next_event_id = 2u;

    memset(ops, 0, sizeof(*ops));
    ops->user = f;
    ops->stat = op_stat;
    ops->list = op_list;
    ops->password_verify = op_pw_verify;
    ops->lockout_load = op_lock_load;
    ops->lockout_save = op_lock_save;
    ops->session_open = op_sess_open;
    ops->session_close = op_sess_close;
    ops->admin_submit = op_submit;
    ops->admin_poll = op_poll;
    ops->admin_cancel = op_cancel;
    ops->sync_plan = op_sync_plan;
    ops->sync_next = op_sync_next;
    ops->event_reserve = op_event_reserve;
    ops->time_set = op_time_set;
    ops->utc_ms = op_utc_ms;
    ops->write = op_write;

    memset(&f->events[0], 0, sizeof(f->events[0]));
    f->events[0].id = 1u;
    f->events[0].occurred_ms = 1798761600123ULL;
    f->events[0].time_trusted = 1u;
    f->events[0].kind = NET_BOARD_EV_UNLOCK;
    f->events[0].method = 'R';
    f->events[0].person_id = 7u;
    f->events[0].uid[0] = 0x01u; f->events[0].uid[1] = 0x02u;
    f->events[0].uid[2] = 0x03u; f->events[0].uid[3] = 0x04u;
    f->events[0].uid_len = 4u;
    memset(&f->events[1], 0, sizeof(f->events[1]));
    f->events[1].id = 2u;
    f->events[1].occurred_ms = 1798761600456ULL;
    f->events[1].time_trusted = 0u;
    f->events[1].kind = NET_BOARD_EV_DENY;
    f->events[1].method = 'P';
    f->events[1].person_id = 0u;
    f->event_count = 2u;
}

int main(void)
{
    net_board_t nb;
    fake_t f;
    net_board_ops_t ops;
    uint32_t now = 1000u;
    uint32_t seq = 0u;
    char line[512];

    setup(&f, &ops);

    /* 1. 初始化参数校验。 */
    CHECK(net_board_init(&nb, "bad id", "0.4.0", &ops) != 0);
    CHECK(net_board_init(&nb, "lock-net-01", "0.4.0-mcu", &ops) == 0);
    /* 固件标识过长（加 -p12 后缀后 >48）拒绝初始化。 */
    CHECK(net_board_init(&nb, "lock-net-01", "0123456789012345678901234567890123456789012345", &ops) != 0);

    /* 2. 连接建立：HELLO 首帧精确格式（firmware 末尾声明 -p12 长码能力）。 */
    CHECK(net_board_connection_up(&nb, now) == 0);
    net_board_loop(&nb, now);
    EXPECT(&f, "\x1e{\"v\":6,\"id\":1,\"kind\":\"request\",\"op\":\"HELLO\",\"payload\":{\"deviceId\":\"lock-net-01\",\"firmware\":\"0.4.0-mcu-p12\"}}\n");

    /* 3. HELLO 前收到 SYNC → 未就绪 6。 */
    seq = 1u;
    feed(&nb, &f, "\x1e{\"v\":6,\"id\":1,\"kind\":\"request\",\"op\":\"SYNC\",\"payload\":{\"afterEventId\":0}}\n", now);
    EXPECT(&f, "\x1e{\"v\":6,\"id\":1,\"kind\":\"error\",\"op\":\"SYNC\",\"payload\":{\"code\":6}}\n");

    /* 4. HELLO 应答 → 校时；随后 STAT/PING 精确回包。 */
    feed(&nb, &f, "\x1e{\"v\":6,\"id\":1,\"kind\":\"reply\",\"op\":\"HELLO\",\"payload\":{\"unixSec\":1798296000}}\n", now);
    CHECK(f.time_set_count == 1);
    CHECK(f.time_set_val == 1798296000u);
    CHECK(net_board_hello_done(&nb) == 1);
    EXPECT(&f, "");
    seq = 2u;
    feed(&nb, &f, "\x1e{\"v\":6,\"id\":2,\"kind\":\"request\",\"op\":\"PING\",\"payload\":{}}\n", now);
    EXPECT(&f, "\x1e{\"v\":6,\"id\":2,\"kind\":\"reply\",\"op\":\"PING\",\"payload\":{}}\n");
    feed(&nb, &f, "\x1e{\"v\":6,\"id\":3,\"kind\":\"request\",\"op\":\"STAT\",\"payload\":{}}\n", now);
    EXPECT(&f, "\x1e{\"v\":6,\"id\":3,\"kind\":\"reply\",\"op\":\"STAT\",\"payload\":{\"state\":0,\"cards\":2,\"fingerprints\":1}}\n");

    /* 5. SYNC 回放：先 count 回包，再按序回放事件（含未绑定/不可信时间）。 */
    feed(&nb, &f, "\x1e{\"v\":6,\"id\":4,\"kind\":\"request\",\"op\":\"SYNC\",\"payload\":{\"afterEventId\":0}}\n", now);
    EXPECT(&f,
           "\x1e{\"v\":6,\"id\":4,\"kind\":\"reply\",\"op\":\"SYNC\",\"payload\":{\"count\":2}}\n"
           "\x1e{\"v\":6,\"id\":1,\"kind\":\"event\",\"op\":\"UNLOCK\",\"payload\":{\"method\":\"R\",\"uid\":\"01020304\",\"userId\":7},\"ts\":1798761600123}\n"
           "\x1e{\"v\":6,\"id\":2,\"kind\":\"event\",\"op\":\"DENY\",\"payload\":{\"method\":\"P\",\"userId\":null},\"ts\":0}\n");
    CHECK(net_board_synced(&nb) == 1);
    seq = 4u;

    /* 6. 重复请求：同 seq 同参数回放缓存的同一应答；同 seq 不同参数 → code 10。 */
    feed(&nb, &f, "\x1e{\"v\":6,\"id\":2,\"kind\":\"request\",\"op\":\"PING\",\"payload\":{}}\n", now);
    EXPECT(&f, "\x1e{\"v\":6,\"id\":2,\"kind\":\"reply\",\"op\":\"PING\",\"payload\":{}}\n");
    feed(&nb, &f, "\x1e{\"v\":6,\"id\":2,\"kind\":\"request\",\"op\":\"STAT\",\"payload\":{}}\n", now);
    EXPECT(&f, "\x1e{\"v\":6,\"id\":2,\"kind\":\"error\",\"op\":\"STAT\",\"payload\":{\"code\":10}}\n");

    /* 7. 未登录管理指令 → code 8；不调用 admin_submit。 */
    seq = 5u;
    feed(&nb, &f, "\x1e{\"v\":6,\"id\":5,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"123456\"}}\n", now);
    EXPECT(&f, "\x1e{\"v\":6,\"id\":5,\"kind\":\"error\",\"op\":\"SETPW\",\"payload\":{\"code\":8}}\n");
    CHECK(f.submit_count == 0);

    /* 8. AUTH 失败 5 次锁定：前 4 次 code 8，第 5 次 code 11；锁定期内正确口令也 11。 */
    {
        int i;
        for (i = 0; i < 4; i++)
        {
            seq++;
            snprintf(line, sizeof(line),
                     "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"AUTH\",\"payload\":{\"password\":\"wrong-password-000\"}}\n",
                     (unsigned)seq);
            feed(&nb, &f, line, now);
            HAS(&f, "\"v\":6");
            CHECK(nb.stat_auth_fail == (uint32_t)(i + 1));
        }
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"AUTH\",\"payload\":{\"password\":\"wrong-password-000\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        HAS(&f, "\"v\":6");
        CHECK(f.lock_until != 0u);
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"AUTH\",\"payload\":{\"password\":\"%s\"}}\n",
                 (unsigned)seq, f.pw);
        feed(&nb, &f, line, now);
        HAS(&f, "\"v\":6");
        CHECK(net_board_admin_session(&nb) == 0u);
        CHECK(f.session_open_count == 0);
    }

    /* 9. 锁定到期后正确口令登录成功，会话打开（掩码 0xFE：含 op7 远程开锁）。 */
    now += NET_BOARD_LOCKOUT_MS + 1u;
    f.unix_ms += (uint64_t)(NET_BOARD_LOCKOUT_MS + 1u);
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"AUTH\",\"payload\":{\"password\":\"%s\"}}\n",
             (unsigned)seq, f.pw);
    feed(&nb, &f, line, now);
    HAS(&f, "\"v\":6");
    CHECK(f.session_open_count == 1);
    CHECK(f.last_mask == NET_BOARD_ADMIN_OP_MASK);
    CHECK(net_board_admin_session(&nb) != 0u);
    CHECK(nb.stat_auth_ok == 1u);

    /* 10. SETPW：受理后不立即回包；终态成功才回 {} 并续期会话。 */
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"123456\"}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    EXPECT(&f, "");
    CHECK(f.submit_count == 1);
    CHECK(f.last_req.op == NET_BOARD_OP_PIN_SET);
    CHECK(strcmp(f.last_req.pin, "123456") == 0);
    CHECK(f.last_req.user_id == 0u);
    memset(&f.poll_res, 0, sizeof(f.poll_res));
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_PIN_SET;
    f.poll_res.rc = 0;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"v\":6");
    CHECK(nb.stat_admin_ok == 1u);

    /* 11. 拒绝带归属的旧请求，普通 SETPW 仍保留终态失败映射。 */
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"654321\",\"userId\":7}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    HAS(&f, "\"code\":7");
    CHECK(f.submit_count == 1);
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"654321\"}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    EXPECT(&f, "");
    CHECK(f.last_req.user_id == 0u);
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_PIN_SET;
    f.poll_res.rc = -3;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"code\":13");
    CHECK(nb.stat_admin_fail == 1u);

    /* 11b. 可变长度 PIN：12 位含前导零完整透传（不截断），5/13 位与非数字→code 7。 */
    {
        int submits_before = f.submit_count;
        uint32_t inv_before = nb.stat_invalid;
        char exp[160];

        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"001234567890\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.submit_count == submits_before + 1);
        CHECK(strcmp(f.last_req.pin, "001234567890") == 0);
        CHECK(f.last_req.user_id == 0u);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_PIN_SET;
        f.poll_res.rc = 0;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"SETPW\",\"payload\":{}}\n",
                 (unsigned)seq);
        EXPECT(&f, exp);

        submits_before = f.submit_count;
        inv_before = nb.stat_invalid;
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"12345\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, ""); /* 非法参数帧不得执行、续活或回显 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"1234567890123\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"12345a\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(nb.stat_invalid >= inv_before + 3u);
        CHECK(f.submit_count == submits_before);
    }

    /* 12. CARDADD：提交后等 ACCEPTED 才回 WAIT；录入期间其他指令 BUSY；FINAL 带真实 UID 发终态事件。 */
    {
        uint32_t cardadd_seq;
        char exp[256];
        seq++;
        cardadd_seq = seq;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"CARDADD\",\"payload\":{\"userId\":7}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, ""); /* 入队≠受理：ACCEPTED 前不回 WAIT */
        CHECK(nb.pending_valid == 1u);
        CHECK(f.last_req.op == NET_BOARD_OP_CARD_ENROLL);
        /* ACCEPTED：回 WAIT，仍等待终态 */
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_CARD_ENROLL;
        f.poll_res.kind = NET_BOARD_RES_ACCEPTED;
        f.poll_res.rc = 0;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"CARDADD\",\"payload\":{\"status\":\"WAIT\"}}\n",
                 (unsigned)cardadd_seq);
        EXPECT(&f, exp);
        CHECK(nb.pending_valid == 1u);
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"SETPW\",\"payload\":{\"pin\":\"111111\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        HAS(&f, "\"v\":6");
        CHECK(f.submit_count == 4); /* 前三次 SETPW + 本次 CARDADD，不因 BUSY 再提交 */
        /* FINAL：真实 UID → 终态事件 OK（不再回 WAIT） */
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_CARD_ENROLL;
        f.poll_res.kind = NET_BOARD_RES_FINAL;
        f.poll_res.rc = 0;
        f.poll_res.uid[0] = 0xA1u; f.poll_res.uid[1] = 0xB2u;
        f.poll_res.uid[2] = 0xC3u; f.poll_res.uid[3] = 0xD4u;
        f.poll_res.uid_len = 4u;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        EXPECT(&f,
               "\x1e{\"v\":6,\"id\":3,\"kind\":\"event\",\"op\":\"CARDADD\",\"payload\":{\"status\":\"OK\",\"uid\":\"A1B2C3D4\"},\"ts\":1798296300001}\n");
        CHECK(nb.pending_valid == 0u);
    }

    /* 13. FPADD：ACCEPTED → WAIT；FINAL → 终态事件 OK page 3。 */
    {
        uint32_t fpadd_seq;
        char exp[256];
        seq++;
        fpadd_seq = seq;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"FPADD\",\"payload\":{}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(nb.pending_valid == 1u);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_FP_ENROLL;
        f.poll_res.kind = NET_BOARD_RES_ACCEPTED;
        f.poll_res.rc = 0;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"FPADD\",\"payload\":{\"status\":\"WAIT\"}}\n",
                 (unsigned)fpadd_seq);
        EXPECT(&f, exp);
        f.poll_res.kind = NET_BOARD_RES_FINAL;
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_FP_ENROLL;
        f.poll_res.rc = 0;
        f.poll_res.page = 3u;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        EXPECT(&f,
               "\x1e{\"v\":6,\"id\":4,\"kind\":\"event\",\"op\":\"FPADD\",\"payload\":{\"status\":\"OK\",\"page\":3},\"ts\":1798296300001}\n");
    }

    /* 14. FPDEL：等真实删除终态才回包；失败 -3 → code 5。 */
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"FPDEL\",\"payload\":{\"page\":3}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    EXPECT(&f, "");
    CHECK(f.last_req.op == NET_BOARD_OP_FP_DELETE);
    CHECK(f.last_req.page == 3u);
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_FP_DELETE;
    f.poll_res.rc = 0;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"v\":6");
    CHECK(nb.stat_admin_ok == 5u);
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"FPDEL\",\"payload\":{\"page\":999}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    EXPECT(&f, "");
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_FP_DELETE;
    f.poll_res.rc = -3;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"v\":6");
    CHECK(nb.stat_admin_fail == 2u);

    /* 15. CARDDEL：uid 解析；成功回 {}。 */
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"CARDDEL\",\"payload\":{\"uid\":\"A1B2C3D4\"}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    EXPECT(&f, "");
    CHECK(f.last_req.op == NET_BOARD_OP_CARD_REVOKE);
    CHECK(f.last_req.uid_len == 4u);
    CHECK(f.last_req.uid[0] == 0xA1u && f.last_req.uid[3] == 0xD4u);
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_CARD_REVOKE;
    f.poll_res.rc = 0;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"v\":6");
    CHECK(nb.stat_admin_ok == 6u);

    /* 16. UNLOCK：经 rtos_admin op=7；ACCEPTED 忽略，FINAL 成功回 {}，-23 → BUSY 1。 */
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"UNLOCK\",\"payload\":{}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    EXPECT(&f, "");
    CHECK(f.last_req.op == NET_BOARD_OP_REMOTE_UNLOCK);
    memset(&f.poll_res, 0, sizeof(f.poll_res));
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_REMOTE_UNLOCK;
    f.poll_res.kind = NET_BOARD_RES_ACCEPTED;
    f.poll_res.rc = 0;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    EXPECT(&f, ""); /* ACCEPTED 不提前回包 */
    CHECK(nb.pending_valid == 1u);
    f.poll_res.kind = NET_BOARD_RES_FINAL;
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_REMOTE_UNLOCK;
    f.poll_res.rc = 0;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"op\":\"UNLOCK\"");
    CHECK(nb.pending_valid == 0u);
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"UNLOCK\",\"payload\":{}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    EXPECT(&f, "");
    CHECK(f.last_req.op == NET_BOARD_OP_REMOTE_UNLOCK);
    memset(&f.poll_res, 0, sizeof(f.poll_res));
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_REMOTE_UNLOCK;
    f.poll_res.kind = NET_BOARD_RES_FINAL;
    f.poll_res.rc = -23;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"code\":1");

    /* 17. TIME 请求：校时并回 {}。 */
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TIME\",\"payload\":{\"unixSec\":1798299999}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    HAS(&f, "\"v\":6");
    CHECK(f.time_set_val == 1798299999u);

    /* 18. 非法记录丢弃不回显：BOM/空格/键序错误/版本错误/缺终止符。 */
    {
        uint32_t inv_before = nb.stat_invalid;
        uint32_t out_before = nb.stat_frames_out;
        feed(&nb, &f, "\x1e\xEF\xBB\xBF{\"v\":6,\"id\":999,\"kind\":\"request\",\"op\":\"PING\",\"payload\":{}}\n", now);
        feed(&nb, &f, "\x1e{\"v\":6,\"id\": 998,\"kind\":\"request\",\"op\":\"PING\",\"payload\":{}}\n", now);
        feed(&nb, &f, "\x1e{\"v\":5,\"id\":997,\"kind\":\"request\",\"op\":\"PING\",\"payload\":{}}\n", now);
        feed(&nb, &f, "\x1e{\"v\":6,\"id\":996,\"kind\":\"request\",\"op\":\"TIME\",\"payload\":{\"unixSec\":1,\"x\":2}}\n", now);
        feed(&nb, &f, "\x1e{\"v\":6,\"id\":995,\"kind\":\"request\",\"op\":\"PING\",\"payload\":{\"a\":1}}\n", now);
        feed(&nb, &f, "\x1e{\"v\":6,\"id\":994,\"kind\":\"request\",\"op\":\"AUTH\",\"payload\":{\"password\":\"a\xFF\xFE" "b\"}}\n", now);
        feed(&nb, &f, "\x1e{\"v\":6,\"id\":993,\"kind\":\"request\",\"op\":\"PING\",\"payload\":{}}", now);
        EXPECT(&f, "");
        CHECK(nb.stat_invalid >= inv_before + 6u);
        CHECK(nb.stat_frames_out == out_before);
    }

    /* 18b. MODE / TEMPPW（op8..14）：查询/设置/ADD/LIST/详情/DEL/CLR 与错误码映射、长码透传。 */
    {
        char exp[256];
        int submits_before;
        uint32_t inv_before;

        /* (a) MODE PEEK 查询：提交后不立即回包；终态回 {"enabled":true}。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"MODE\",\"payload\":{\"mode\":\"PEEK\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.last_req.op == NET_BOARD_OP_MODE_PEEK_GET);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_MODE_PEEK_GET;
        f.poll_res.rc = 0;
        f.poll_res.flag = 1u;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"MODE\",\"payload\":{\"enabled\":true}}\n",
                 (unsigned)seq);
        EXPECT(&f, exp);

        /* (b) MODE PEEK 设置开启：flag=1 透传，成功空结果。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"MODE\",\"payload\":{\"mode\":\"PEEK\",\"enabled\":true}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.last_req.op == NET_BOARD_OP_MODE_PEEK_SET);
        CHECK(f.last_req.flag == 1u);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_MODE_PEEK_SET;
        f.poll_res.rc = 0;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"MODE\",\"payload\":{}}\n",
                 (unsigned)seq);
        EXPECT(&f, exp);

        /* (c) TEMPPW ADD：12 位含前导零完整透传（不截断），成功空结果。 */
        submits_before = f.submit_count;
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"ADD\",\"pin\":\"001234567890\",\"expireSec\":1798300000,\"maxUses\":5}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.submit_count == submits_before + 1);
        CHECK(f.last_req.op == NET_BOARD_OP_TEMP_ADD);
        CHECK(strcmp(f.last_req.pin, "001234567890") == 0);
        CHECK(f.last_req.expire_sec == 1798300000u);
        CHECK(f.last_req.max_uses == 5u);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_ADD;
        f.poll_res.rc = 0;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"TEMPPW\",\"payload\":{}}\n",
                 (unsigned)seq);
        EXPECT(&f, exp);

        /* (d) TEMPPW ADD 与有效临时码重复（业务状态 6）→ code 10。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"ADD\",\"pin\":\"111111\",\"expireSec\":1798300000,\"maxUses\":0}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_ADD;
        f.poll_res.rc = 6;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        HAS(&f, "\"code\":10");

        /* (e) TEMPPW ADD 有效项已满（业务状态 4）→ code 12。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"ADD\",\"pin\":\"222222\",\"expireSec\":1798300000,\"maxUses\":0}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_ADD;
        f.poll_res.rc = 4;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        HAS(&f, "\"code\":12");

        /* (f) 5 位非法 PIN 的 TEMPPW ADD：结构非法丢弃，不提交、不回显。 */
        submits_before = f.submit_count;
        inv_before = nb.stat_invalid;
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"ADD\",\"pin\":\"12345\",\"expireSec\":1798300000,\"maxUses\":0}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.submit_count == submits_before);
        CHECK(nb.stat_invalid >= inv_before + 1u);

        /* (g) TEMPPW LIST：返回有效项数量。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"LIST\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.last_req.op == NET_BOARD_OP_TEMP_LIST);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_LIST;
        f.poll_res.rc = 0;
        f.poll_res.count = 2u;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"TEMPPW\",\"payload\":{\"count\":2}}\n",
                 (unsigned)seq);
        EXPECT(&f, exp);

        /* (h) TEMPPW 按索引读详情：回 ref/expireSec/maxUses/left（只脱敏元数据）。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"index\":3}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.last_req.op == NET_BOARD_OP_TEMP_GET);
        CHECK(f.last_req.index == 3u);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_GET;
        f.poll_res.rc = 0;
        strcpy(f.poll_res.ref, "t0123456789abcdef");
        f.poll_res.expire_sec = 1798300000u;
        f.poll_res.max_uses = 5u;
        f.poll_res.left = 4u;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"TEMPPW\",\"payload\":{\"ref\":\"t0123456789abcdef\",\"expireSec\":1798300000,\"maxUses\":5,\"left\":4}}\n",
                 (unsigned)seq);
        EXPECT(&f, exp);

        /* (i) TEMPPW 详情索引不存在（-3）→ code 4。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"index\":9}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_GET;
        f.poll_res.rc = -3;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        HAS(&f, "\"code\":4");

        /* (j) TEMPPW DEL 按 ref：ref 完整透传，成功空结果。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"DEL\",\"ref\":\"t0123456789abcdef\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.last_req.op == NET_BOARD_OP_TEMP_DEL);
        CHECK(strcmp(f.last_req.ref, "t0123456789abcdef") == 0);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_DEL;
        f.poll_res.rc = 0;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"TEMPPW\",\"payload\":{}}\n",
                 (unsigned)seq);
        EXPECT(&f, exp);

        /* (k) TEMPPW DEL ref 不存在（业务状态 9）→ code 4。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"DEL\",\"ref\":\"tffffffffffffffff\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_DEL;
        f.poll_res.rc = 9;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        HAS(&f, "\"code\":4");

        /* (l) TEMPPW CLR：成功空结果。 */
        seq++;
        snprintf(line, sizeof(line),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"CLR\"}}\n",
                 (unsigned)seq);
        feed(&nb, &f, line, now);
        EXPECT(&f, "");
        CHECK(f.last_req.op == NET_BOARD_OP_TEMP_CLR);
        memset(&f.poll_res, 0, sizeof(f.poll_res));
        f.poll_res.req_id = f.last_req.req_id;
        f.poll_res.op = NET_BOARD_OP_TEMP_CLR;
        f.poll_res.rc = 0;
        f.poll_has = 1;
        net_board_loop(&nb, now);
        snprintf(exp, sizeof(exp),
                 "\x1e{\"v\":6,\"id\":%u,\"kind\":\"reply\",\"op\":\"TEMPPW\",\"payload\":{}}\n",
                 (unsigned)seq);
        EXPECT(&f, exp);

        /* (m) 未授权（无会话）：MODE/TEMPPW 一律 code 8，不提交。 */
        {
            uint32_t saved_sid = nb.admin_session;
            int submit_mark = f.submit_count;
            nb.admin_session = 0u;
            seq++;
            snprintf(line, sizeof(line),
                     "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"MODE\",\"payload\":{\"mode\":\"PEEK\"}}\n",
                     (unsigned)seq);
            feed(&nb, &f, line, now);
            HAS(&f, "\"code\":8");
            seq++;
            snprintf(line, sizeof(line),
                     "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"LIST\"}}\n",
                     (unsigned)seq);
            feed(&nb, &f, line, now);
            HAS(&f, "\"code\":8");
            CHECK(f.submit_count == submit_mark);
            nb.admin_session = saved_sid; /* 恢复会话，后续用例继续 */
            nb.admin_at_ms = now;
        }

        /* (n) 结构/语法非法一律丢弃（不回显、不提交）：覆盖各可选组件的越界与类型错误。 */
        {
            uint32_t inv_before = nb.stat_invalid;
            int smark = f.submit_count;
            /* MODE.enabled 必须为布尔，数字 1/0 亦非法。 */
            seq++;
            snprintf(line, sizeof(line),
                     "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"MODE\",\"payload\":{\"mode\":\"PEEK\",\"enabled\":1}}\n",
                     (unsigned)seq);
            feed(&nb, &f, line, now);
            EXPECT(&f, "");
            /* TEMPPW 索引 32 越界（有效 0..31）。 */
            seq++;
            snprintf(line, sizeof(line),
                     "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"index\":32}}\n",
                     (unsigned)seq);
            feed(&nb, &f, line, now);
            EXPECT(&f, "");
            /* TEMPPW DEL ref 必须为小写十六进制（大写非法）。 */
            seq++;
            snprintf(line, sizeof(line),
                     "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"DEL\",\"ref\":\"T0123456789ABCDEF\"}}\n",
                     (unsigned)seq);
            feed(&nb, &f, line, now);
            EXPECT(&f, "");
            /* TEMPPW ADD maxUses 256 越界（0..255）。 */
            seq++;
            snprintf(line, sizeof(line),
                     "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"TEMPPW\",\"payload\":{\"action\":\"ADD\",\"pin\":\"123456\",\"expireSec\":1798300000,\"maxUses\":256}}\n",
                     (unsigned)seq);
            feed(&nb, &f, line, now);
            EXPECT(&f, "");
            CHECK(nb.stat_invalid >= inv_before + 4u);
            CHECK(f.submit_count == smark);
        }
    }

    {
        unsigned j;
        static const char *const commands[] = {"CARDADD","FPADD","SETPW","MODE","TEMPPW"};
        static const char *const args[] = {"{}","{}","{\"pin\":\"001234\"}",
            "{\"mode\":\"PEEK\",\"enabled\":true}",
            "{\"action\":\"ADD\",\"pin\":\"001234\",\"expireSec\":1798300000,\"maxUses\":5}"};
        snprintf(line, sizeof(line), "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"CARDLIST\",\"payload\":{\"offset\":0}}\n", (unsigned)++seq);
        for (j = 0; j < 2; j++)
        {
            feed(&nb, &f, line, now);
            CHECK(f.out_len > 1536u && f.out_len <= 2048u);
            HAS(&f, "\"uid\":\"1F000000000000000000\",\"userId\":4294967295");
        }
        snprintf(line, sizeof(line), "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"FPLIST\",\"payload\":{}}\n", (unsigned)++seq);
        feed(&nb, &f, line, now);
        HAS(&f, "\"items\":[{\"page\":999,\"userId\":null}]");
        snprintf(line, sizeof(line), "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"FPLIST\",\"payload\":{\"afterPage\":999}}\n", (unsigned)++seq);
        feed(&nb, &f, line, now);
        HAS(&f, "\"items\":[]");
        for (j = 0; j < 5; j++)
        {
            snprintf(line, sizeof(line), "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"%s\",\"payload\":%s}\n", (unsigned)++seq, commands[j], args[j]);
            feed(&nb, &f, line, now);
            CHECK(nb.pending_valid);
            memset(&f.poll_res, 0, sizeof(f.poll_res));
            f.poll_res.req_id = f.last_req.req_id;
            f.poll_res.op = f.last_req.op;
            f.poll_res.rc = -5;
            f.poll_has = 1;
            net_board_loop(&nb, now);
            HAS(&f, "\"code\":14");
        }
    }

    /* Once WAIT was acknowledged, a persistence failure is an event, never a second reply. */
    snprintf(line, sizeof(line), "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"FPADD\",\"payload\":{}}\n", (unsigned)++seq);
    feed(&nb, &f, line, now);
    memset(&f.poll_res, 0, sizeof(f.poll_res));
    f.poll_res.req_id = f.last_req.req_id;
    f.poll_res.op = NET_BOARD_OP_FP_ENROLL;
    f.poll_res.kind = NET_BOARD_RES_ACCEPTED;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"status\":\"WAIT\"");
    f.poll_res.kind = NET_BOARD_RES_FINAL;
    f.poll_res.rc = -5;
    f.poll_has = 1;
    net_board_loop(&nb, now);
    HAS(&f, "\"status\":\"FAIL\",\"code\":14");
    snprintf(line, sizeof(line), "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"CARDLIST\",\"payload\":{\"offset\":256}}\n", (unsigned)++seq);
    feed(&nb, &f, line, now);
    HAS(&f, "\"code\":7}");

    /* 19. 断线：清会话/取消待决；重连重新 HELLO，不重放旧事件。 */
    seq++;
    snprintf(line, sizeof(line),
             "\x1e{\"v\":6,\"id\":%u,\"kind\":\"request\",\"op\":\"CARDADD\",\"payload\":{}}\n",
             (unsigned)seq);
    feed(&nb, &f, line, now);
    EXPECT(&f, "");
    CHECK(nb.pending_valid == 1u);
    {
        int closes = f.session_close_count;
        net_board_connection_down(&nb);
        CHECK(f.session_close_count == closes + 1);
        CHECK(f.cancel_count == 1);
        CHECK(nb.pending_valid == 0u);
        CHECK(net_board_admin_session(&nb) == 0u);
        CHECK(net_board_hello_done(&nb) == 0);
        CHECK(net_board_fatal(&nb) == 0);
    }
    now += 1000u;
    CHECK(net_board_connection_up(&nb, now) == 0);
    net_board_loop(&nb, now);
    EXPECT(&f, "\x1e{\"v\":6,\"id\":1,\"kind\":\"request\",\"op\":\"HELLO\",\"payload\":{\"deviceId\":\"lock-net-01\",\"firmware\":\"0.4.0-mcu-p12\"}}\n");

    /* 20. 首帧 8 s 超时 → fatal。 */
    net_board_loop(&nb, now + NET_BOARD_HELLO_TIMEOUT_MS);
    CHECK(net_board_fatal(&nb) == 1);

    /* 21. AUTH 失败计数跨重连保留（lockout_save 已写）。 */
    CHECK(f.lockout_save_count >= 5);

    if (fails == 0)
    {
        printf("test_net_board: PASS (session, management, list and storage cases)\n");
        return 0;
    }
    printf("test_net_board: FAIL (%d)\n", fails);
    return 1;
}
