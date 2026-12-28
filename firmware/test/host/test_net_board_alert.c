/*
 * test_net_board_alert.c — net_board 事件编码 ALERT（门久开）白盒单测。
 *
 * 通过 #include 真实 net_board.c 直接调用 static event_encode，用真实 C 编码产生
 * ALERT active / recovered 帧，断言与 gateway contract（web/contract.mjs）及
 * docs/04 §4.2 完全一致：active 无 refId；recovered 携带 refId=active 事件号；
 * 不可信时间发 ts=0；非法 alert_status 拒绝编码不产帧。
 * 覆盖实时（live_poll 走同一 event_encode）与 SYNC 回放（server 解码端 test/door-alert-*.test）
 * 两条路径共享此编码；本测试聚焦编码正确性，网关解码由 server 单测验证。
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
    char   out[4096];
    size_t out_len;
} cap_t;

static int op_write(void *u, const uint8_t *data, size_t len)
{
    cap_t *c = (cap_t *)u;
    if ((c->out_len + len) >= sizeof(c->out)) { return -1; }
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
    c->out[c->out_len] = '\0';
    return (int)len;
}

static void reset(cap_t *c)
{
    c->out_len = 0u;
    c->out[0] = '\0';
}

static void expect(cap_t *c, const char *exp, int line)
{
    if ((c->out_len != strlen(exp)) || (memcmp(c->out, exp, c->out_len) != 0))
    {
        printf("FAIL line %d\n  exp: %s\n  got: %s\n", line, exp, c->out);
        g_failures++;
    }
    reset(c);
}
#define EXPECT(c, s) expect((c), (s), __LINE__)

int main(void)
{
    net_board_t nb;
    net_board_ops_t ops;
    cap_t cap;
    net_board_event_t ev;

    memset(&cap, 0, sizeof(cap));
    memset(&ops, 0, sizeof(ops));
    ops.user = &cap;
    ops.write = op_write;

    CHECK(net_board_init(&nb, "lock-net-01", "0.5.0-mcu", &ops) == 0);
    /* 建立连接并冲掉 HELLO 首帧，使后续捕获只含 ALERT。 */
    CHECK(net_board_connection_up(&nb, 1000u) == 0);
    net_board_loop(&nb, 1000u);
    reset(&cap);

    /* 1. active：status=active，无 refId，带可信 ts。 */
    memset(&ev, 0, sizeof(ev));
    ev.id = 5u;
    ev.occurred_ms = 1798761600123ULL;
    ev.time_trusted = 1u;
    ev.kind = NET_BOARD_EV_ALERT;
    ev.alert_status = 0u;
    CHECK(event_encode(&nb, &ev, 0u) == 0);
    net_board_loop(&nb, 2000u);
    EXPECT(&cap,
           "\x1e{\"v\":6,\"id\":5,\"kind\":\"event\",\"op\":\"ALERT\","
           "\"payload\":{\"type\":\"door_long\",\"status\":\"active\"},"
           "\"ts\":1798761600123}\n");

    /* 2. recovered：status=recovered，携带 refId=5（指向 active 事件号）。 */
    memset(&ev, 0, sizeof(ev));
    ev.id = 9u;
    ev.occurred_ms = 1798761660000ULL;
    ev.time_trusted = 1u;
    ev.kind = NET_BOARD_EV_ALERT;
    ev.alert_status = 1u;
    ev.ref_id = 5u;
    CHECK(event_encode(&nb, &ev, 0u) == 0);
    net_board_loop(&nb, 3000u);
    EXPECT(&cap,
           "\x1e{\"v\":6,\"id\":9,\"kind\":\"event\",\"op\":\"ALERT\","
           "\"payload\":{\"type\":\"door_long\",\"status\":\"recovered\",\"refId\":5},"
           "\"ts\":1798761660000}\n");

    /* 3. 不可信时间 → ts=0（不虚构），仍编码 active。 */
    memset(&ev, 0, sizeof(ev));
    ev.id = 12u;
    ev.occurred_ms = 1798761720000ULL;
    ev.time_trusted = 0u;
    ev.kind = NET_BOARD_EV_ALERT;
    ev.alert_status = 0u;
    CHECK(event_encode(&nb, &ev, 0u) == 0);
    net_board_loop(&nb, 4000u);
    EXPECT(&cap,
           "\x1e{\"v\":6,\"id\":12,\"kind\":\"event\",\"op\":\"ALERT\","
           "\"payload\":{\"type\":\"door_long\",\"status\":\"active\"},"
           "\"ts\":0}\n");

    /* 4. 非法 alert_status(>1) → 拒绝编码，不产出帧。 */
    memset(&ev, 0, sizeof(ev));
    ev.id = 13u;
    ev.time_trusted = 1u;
    ev.kind = NET_BOARD_EV_ALERT;
    ev.alert_status = 2u;
    reset(&cap);
    CHECK(event_encode(&nb, &ev, 0u) != 0);
    net_board_loop(&nb, 5000u);
    CHECK(cap.out_len == 0u);

    /* 5. 结构尺寸报告（供 RAM 评估；ALERT 未放大共享事件结构尺寸以外的状态）。 */
    printf("sizeof(net_board_event_t)=%u\n", (unsigned)sizeof(net_board_event_t));

    printf("test_net_board_alert: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}