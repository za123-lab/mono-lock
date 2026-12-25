/*
 * test_m2_finger.c — M2/FW1 指纹状态机主机回归（纯 C，独立于 FreeRTOS/HAL）。
 *
 * 夹具（torque）：用 test/host/fp_stub/h1_io.h 替换板级头，模拟 USART1 控制台与
 * USART2 模块收发，由测试按命令字逐条注入应答。覆盖 docs/22 F01～F07 及关键竞态，
 * 每题独立初始化，失败返回非零并打印用例名与期望/实际命令字。
 *
 * 说明：仅验证主机模拟行为，不代表实物协议已核；地址/时序以 H1 核实后为准。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "h1_io.h"
#include "fpm10a.h"
#include "m2_finger.h"

static int g_checks = 0;
static int g_failures = 0;
static const char *g_case = "";

#define CHECK(cond) \
    do \
    { \
        g_checks++; \
        if (!(cond)) \
        { \
            g_failures++; \
            printf("FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #cond); \
        } \
    } while (0)

#define ACK_ADDR 0xFFFFFFFFu

/* ---------------- USART1 控制台 RX（喂命令行） ---------------- */
static uint8_t con_q[2048];
static int con_n;

uint32_t bsp_uart1_read_rx(uint8_t *dst, uint32_t cap)
{
    uint32_t k = 0u;

    while ((k < cap) && ((int)k < con_n))
    {
        dst[k] = con_q[k];
        k++;
    }
    if ((int)k < con_n)
    {
        memmove(con_q, con_q + k, (size_t)(con_n - (int)k));
        con_n -= (int)k;
    }
    else
    {
        con_n = 0;
    }
    return k;
}

/* ---------------- USART1 TX（捕获诊断行） ---------------- */
#define MAXOUT 256
static char out_lines[MAXOUT][192];
static int out_n;
static int g_skip_left; /* >0 时下一次发送返回 SKIPPED_BUSY，用于终态重试测试 */

bsp_uart1_tx_result_t bsp_uart1_send_heartbeat(const uint8_t *d, uint32_t len)
{
    int n = (len < 191u) ? (int)len : 191;
    int i;

    if (g_skip_left > 0)
    {
        g_skip_left--;
        return BSP_UART1_TX_SKIPPED_BUSY;
    }
    if (out_n < MAXOUT)
    {
        for (i = 0; i < n; i++)
        {
            out_lines[out_n][i] = (char)d[i];
        }
        out_lines[out_n][n] = '\0';
        out_n++;
    }
    return BSP_UART1_TX_ACCEPTED;
}

/* ---------------- USART2 模块 RX（注入应答字节） ---------------- */
static uint8_t mrx[8192];
static int mrx_n;

uint32_t bsp_usart2_read(uint8_t *dst, uint32_t cap)
{
    uint32_t k = 0u;

    while ((k < cap) && ((int)k < mrx_n))
    {
        dst[k] = mrx[k];
        k++;
    }
    if ((int)k < mrx_n)
    {
        memmove(mrx, mrx + k, (size_t)(mrx_n - (int)k));
        mrx_n -= (int)k;
    }
    else
    {
        mrx_n = 0;
    }
    return k;
}
void bsp_usart2_flush_rx(void) { mrx_n = 0; }
void bsp_usart2_init(void) {}

/* ---------------- USART2 TX（捕获命令字） ---------------- */
#define MAXTX 512
static uint8_t tx_cmds[MAXTX];
static uint8_t tx_pages[MAXTX];
static int tx_n;
static int g_send_fail;

int bsp_usart2_send(const uint8_t *p, uint32_t len)
{
    (void)len;
    if (g_send_fail != 0)
    {
        return -1;
    }
    if (tx_n < MAXTX)
    {
        tx_cmds[tx_n] = p[9];
        tx_pages[tx_n] = (len == 13u) ? p[10] : 0xFFu;
        tx_n++;
    }
    return 0;
}

/* ---------------- 时钟与循环驱动 ---------------- */
static uint32_t g_now;
static uint32_t g_loopn;
static uint32_t g_base_done;
static uint32_t g_base_ok;

static void tick(uint32_t dt)
{
    g_now += dt;
    m2_finger_loop(g_loopn, g_now);
    g_loopn++;
}

static void feed(const char *s)
{
    while (*s != '\0')
    {
        if (con_n < (int)sizeof(con_q))
        {
            con_q[con_n] = (uint8_t)(*s);
            con_n++;
        }
        s++;
    }
    if (con_n < (int)sizeof(con_q))
    {
        con_q[con_n] = (uint8_t)'\n';
        con_n++;
    }
}

/* ---------------- 应答注入（组帧 + 入 USART2 RX） ---------------- */
static uint16_t mk_frame(uint8_t pid, uint32_t addr, const uint8_t *c, uint16_t n, uint8_t *out)
{
    uint16_t i;
    uint32_t sum;
    uint16_t len = (uint16_t)(n + 2u);

    out[0] = 0xEFu;
    out[1] = 0x01u;
    out[2] = (uint8_t)((addr >> 24) & 0xFFu);
    out[3] = (uint8_t)((addr >> 16) & 0xFFu);
    out[4] = (uint8_t)((addr >> 8) & 0xFFu);
    out[5] = (uint8_t)(addr & 0xFFu);
    out[6] = pid;
    out[7] = (uint8_t)((len >> 8) & 0xFFu);
    out[8] = (uint8_t)(len & 0xFFu);
    for (i = 0u; i < n; i++)
    {
        out[9u + i] = c[i];
    }
    sum = (uint32_t)pid + (uint32_t)out[7] + (uint32_t)out[8];
    for (i = 0u; i < n; i++)
    {
        sum += (uint32_t)c[i];
    }
    out[9u + n] = (uint8_t)((sum >> 8) & 0xFFu);
    out[10u + n] = (uint8_t)(sum & 0xFFu);
    return (uint16_t)(11u + n);
}

static void push_mod(const uint8_t *b, int n)
{
    if (mrx_n + n <= (int)sizeof(mrx))
    {
        memcpy(mrx + mrx_n, b, (size_t)n);
        mrx_n += n;
    }
}

static void inject_full(uint32_t addr, uint8_t pid, const uint8_t *c, uint16_t n)
{
    uint8_t f[256];
    uint16_t fl = mk_frame(pid, addr, c, n, f);
    push_mod(f, (int)fl);
}

static void inject(const uint8_t *c, uint16_t n)
{
    inject_full(ACK_ADDR, FPM10A_PID_ACK, c, n);
}

/* ---------------- 应答脚本（按命令字 FIFO） ---------------- */
typedef struct
{
    uint8_t cmd;
    uint16_t len;
    uint8_t data[80];
    int used;
} rdef_t;
static rdef_t g_rs[192];
static int g_rs_n;

static void script_reset(void) { g_rs_n = 0; }
static void add(uint8_t cmd, const uint8_t *d, uint16_t len)
{
    if (g_rs_n < (int)(sizeof(g_rs) / sizeof(g_rs[0])))
    {
        g_rs[g_rs_n].cmd = cmd;
        g_rs[g_rs_n].len = len;
        memcpy(g_rs[g_rs_n].data, d, len);
        g_rs[g_rs_n].used = 0;
        g_rs_n++;
    }
}
static void add_ack(uint8_t cmd, uint8_t ack) { add(cmd, &ack, 1u); }

static int next_resp(uint8_t cmd, const uint8_t **d, uint16_t *l)
{
    int i;

    for (i = 0; i < g_rs_n; i++)
    {
        if ((g_rs[i].used == 0) && (g_rs[i].cmd == cmd))
        {
            g_rs[i].used = 1;
            *d = g_rs[i].data;
            *l = g_rs[i].len;
            return 1;
        }
    }
    return 0;
}

/* ---------------- 观察/断言辅助 ---------------- */
static int op_done(void)
{
    return (g_m2_fp_ok + g_m2_fp_fail) > g_base_done;
}
static int count_cmd(uint8_t c)
{
    int i;
    int n = 0;
    for (i = 0; i < tx_n; i++)
    {
        if (tx_cmds[i] == c)
        {
            n++;
        }
    }
    return n;
}
static int seq_eq(const uint8_t *exp, int n)
{
    int i;
    if (tx_n != n)
    {
        return 0;
    }
    for (i = 0; i < n; i++)
    {
        if (tx_cmds[i] != exp[i])
        {
            return 0;
        }
    }
    return 1;
}
static int out_has(const char *s)
{
    int i;
    for (i = 0; i < out_n; i++)
    {
        if (strstr(out_lines[i], s) != NULL)
        {
            return 1;
        }
    }
    return 0;
}

static void dump_tx(void)
{
    int i;
    printf("  tx(%d):", tx_n);
    for (i = 0; i < tx_n; i++)
    {
        printf(" %02X", tx_cmds[i]);
    }
    printf("\n");
}

/* ---------------- 初始化与通用推进 ---------------- */
static void fp_reset(void)
{
    con_n = 0;
    mrx_n = 0;
    tx_n = 0;
    out_n = 0;
    g_now = 0u;
    g_loopn = 20u;
    g_skip_left = 0;
    g_send_fail = 0;
    script_reset();
    g_base_done = g_m2_fp_ok + g_m2_fp_fail;
    g_base_ok = g_m2_fp_ok;
    m2_finger_loop(20u, 0u); /* 初始化：发 FP READY，建立 USART2 */
    g_loopn = 21u;
    out_n = 0;
    tx_n = 0;
}

/* gen/sys 内容构造 */
static void sys_para(uint8_t *out, uint16_t capacity)
{
    memset(out, 0, 17u);
    out[0] = (uint8_t)FPM10A_ACK_OK;
    out[5] = (uint8_t)((capacity >> 8) & 0xFFu);
    out[6] = (uint8_t)(capacity & 0xFFu);
}
static uint16_t con_list(uint8_t *out, const uint8_t *table, uint16_t cap, uint16_t count)
{
    out[0] = (uint8_t)FPM10A_ACK_OK;
    uint16_t i;
    uint16_t used = 0u;
    memset(out + 1, 0, 32u);
    for (i = 0u; i < cap; i++)
    {
        out[1u + i / 8u] |= (uint8_t)(table[i] << (i % 8u));
        used += table[i];
    }
    CHECK(used == count);
    return 33u;
}
static uint16_t search_ok(uint8_t *out, uint16_t page, uint16_t score)
{
    out[0] = (uint8_t)FPM10A_ACK_OK;
    out[1] = (uint8_t)((page >> 8) & 0xFFu);
    out[2] = (uint8_t)(page & 0xFFu);
    out[3] = (uint8_t)((score >> 8) & 0xFFu);
    out[4] = (uint8_t)(score & 0xFFu);
    return 5u;
}

/* 通用推进：每轮若收到新命令字，则按脚本注入该命令的应答。 */
static void pump(uint32_t dt, int maxsteps)
{
    int k;

    for (k = 0; k < maxsteps; k++)
    {
        int before = tx_n;
        tick(dt);
        if (op_done())
        {
            return;
        }
        if (tx_n > before)
        {
            uint8_t cmd = tx_cmds[tx_n - 1];
            const uint8_t *d;
            uint16_t l;
            if (next_resp(cmd, &d, &l))
            {
                inject(d, l);
            }
        }
    }
}

/* =====================================================================
 * F01：录入前核实容量与目标页，写前复查，写后核对目标位
 * ===================================================================== */

/* F01-C：空闲页完整成功流程，期望 TX 0F 1F 01 02 01 01 02 05 1F 06 1F，Store=1。 */
static void test_f01c_enroll_ok(void)
{
    static const uint8_t exp[] = { 0x0F, 0x1F, 0x01, 0x02, 0x01, 0x01, 0x02, 0x05, 0x1F, 0x06, 0x1F };
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 1u }; /* 页0空闲，页1占用 */
    uint8_t tr[2] = { 0u, 1u };
    uint8_t tv[2] = { 1u, 1u };
    uint8_t c[80];
    uint16_t n;

    g_case = "F01-C";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);
    n = con_list(c, t0, 2u, 1u);
    add(0x1F, c, n);
    add_ack(0x01, FPM10A_ACK_OK);       /* GEN1 */
    add_ack(0x02, FPM10A_ACK_OK);       /* IMG2TZ1 */
    add_ack(0x01, FPM10A_ACK_NO_FINGER);/* WAIT_RELEASE：已抬指 */
    add_ack(0x01, FPM10A_ACK_OK);       /* GEN2 */
    add_ack(0x02, FPM10A_ACK_OK);       /* IMG2TZ2 */
    add_ack(0x05, FPM10A_ACK_OK);       /* RegModel */
    n = con_list(c, tr, 2u, 1u);        /* 复查：页0仍空闲 */
    add(0x1F, c, n);
    add_ack(0x06, FPM10A_ACK_OK);       /* Store */
    n = con_list(c, tv, 2u, 2u);        /* 写后核对：页0变占用 */
    add(0x1F, c, n);

    feed("enroll 0");
    pump(10u, 400);
    CHECK(op_done());
    if (!seq_eq(exp, 11))
    {
        dump_tx();
    }
    CHECK(seq_eq(exp, 11));
    CHECK(count_cmd(0x06) == 1);
    CHECK(count_cmd(0x0C) == 0);
    CHECK(count_cmd(0x0D) == 0);
    CHECK(out_has("FP ENROLL OK"));
}

/* F01-A：初查目标页已占用 → 不采图、不发 Store。 */
static void test_f01a_page_occupied(void)
{
    static const uint8_t exp[] = { 0x0F, 0x1F };
    uint8_t sys[17];
    uint8_t t0[2] = { 1u, 0u }; /* 页0占用 */
    uint8_t c[80];
    uint16_t n;

    g_case = "F01-A";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);
    n = con_list(c, t0, 2u, 1u);
    add(0x1F, c, n);

    feed("enroll 0");
    pump(10u, 200);
    CHECK(op_done());
    if (!seq_eq(exp, 2))
    {
        dump_tx();
    }
    CHECK(seq_eq(exp, 2));
    CHECK(count_cmd(0x06) == 0);
    CHECK(count_cmd(0x01) == 0); /* 未采图 */
    CHECK(out_has("FAIL"));
}

/* F01-B：初查空闲，合并后复查发现已占用 → 不发 Store。 */
static void test_f01b_recheck_occupied(void)
{
    static const uint8_t exp[] = { 0x0F, 0x1F, 0x01, 0x02, 0x01, 0x01, 0x02, 0x05, 0x1F };
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 1u };
    uint8_t tr[2] = { 1u, 1u }; /* 复查发现页0已占用 */
    uint8_t c[80];
    uint16_t n;

    g_case = "F01-B";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);
    n = con_list(c, t0, 2u, 1u);
    add(0x1F, c, n);
    add_ack(0x01, FPM10A_ACK_OK);
    add_ack(0x02, FPM10A_ACK_OK);
    add_ack(0x01, FPM10A_ACK_NO_FINGER);
    add_ack(0x01, FPM10A_ACK_OK);
    add_ack(0x02, FPM10A_ACK_OK);
    add_ack(0x05, FPM10A_ACK_OK);
    n = con_list(c, tr, 2u, 2u);
    add(0x1F, c, n);

    feed("enroll 0");
    pump(10u, 400);
    CHECK(op_done());
    if (!seq_eq(exp, 9))
    {
        dump_tx();
    }
    CHECK(seq_eq(exp, 9));
    CHECK(count_cmd(0x06) == 0);
    CHECK(out_has("FAIL"));
}

/* =====================================================================
 * F02：取消。写前取消不得再 Store；写后取消只读核对一次，不重写。
 * ===================================================================== */

/* F02-A：采集阶段收到 cancel → 立即取消，Store=0、无第二次提取。 */
static void test_f02a_cancel_early(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 0u };
    uint8_t c[80];
    uint16_t n;

    g_case = "F02-A";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);
    n = con_list(c, t0, 2u, 0u);
    add(0x1F, c, n);

    feed("enroll 0");
    tick(10u); /* 0F 已发 */
    inject(sys, 17u);
    tick(10u); /* 1F 初查已发 */
    inject(c, n);
    tick(10u); /* GEN1(0x01) 已发 */
    feed("cancel");
    tick(10u); /* 采集阶段取消 */

    CHECK(op_done());
    CHECK(count_cmd(0x06) == 0);
    CHECK(count_cmd(0x02) == 0);
}

/* F02-B：合并成功包同轮 cancel → Store=0。 */
static void test_f02b_cancel_at_merge(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 0u };
    uint8_t c[80];
    uint16_t n;
    uint8_t ok = (uint8_t)FPM10A_ACK_OK;
    uint8_t nf = (uint8_t)FPM10A_ACK_NO_FINGER;

    g_case = "F02-B";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);
    n = con_list(c, t0, 2u, 0u);

    feed("enroll 0");
    tick(10u); /* 0F */
    inject(sys, 17u);
    tick(10u); /* 1F 初查 */
    { uint8_t cl[80]; uint16_t cln = con_list(cl, t0, 2u, 0u); inject(cl, cln); }
    (void)n;
    tick(10u); /* GEN1 */
    inject(&ok, 1u);
    tick(10u); /* IMG2TZ1(02) */
    inject(&ok, 1u);
    tick(10u); /* WAIT_RELEASE(01) */
    inject(&nf, 1u);
    tick(10u); /* GEN2(01) */
    inject(&ok, 1u);
    tick(10u); /* IMG2TZ2(02) */
    inject(&ok, 1u);
    tick(10u); /* 05 RegModel 已发 */
    /* 同一轮：注入合并成功应答 + 送入 cancel */
    feed("cancel");
    inject(&ok, 1u);
    tick(10u);

    pump(10u, 100); /* 若还有残留推进，收尾 */
    CHECK(op_done());
    CHECK(count_cmd(0x06) == 0);
}

/* F02-C：写前复查成功包同轮 cancel → Store=0。 */
static void test_f02c_cancel_at_recheck(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 0u };

    uint16_t n;
    uint8_t ok = (uint8_t)FPM10A_ACK_OK;
    uint8_t nf = (uint8_t)FPM10A_ACK_NO_FINGER;

    g_case = "F02-C";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);

    feed("enroll 0");
    tick(10u); inject(sys, 17u);
    tick(10u); { uint8_t cl[80]; uint16_t cln = con_list(cl, t0, 2u, 0u); inject(cl, cln); }
    (void)n;
    tick(10u); inject(&ok, 1u);   /* GEN1 */
    tick(10u); inject(&ok, 1u);   /* IMG2TZ1 */
    tick(10u); inject(&nf, 1u);   /* WAIT_RELEASE */
    tick(10u); inject(&ok, 1u);   /* GEN2 */
    tick(10u); inject(&ok, 1u);   /* IMG2TZ2 */
    tick(10u); inject(&ok, 1u);   /* RegModel */
    tick(10u);                    /* 1F 复查已发 */
    feed("cancel");
    { uint8_t cl[80]; uint16_t cln = con_list(cl, t0, 2u, 0u); inject(cl, cln); }
    tick(10u);

    pump(10u, 100);
    CHECK(op_done());
    CHECK(count_cmd(0x06) == 0);
}

/* F02-D：Store 已发，连续两次 cancel、丢写 ACK → 仅一次原写、至多一次只读核对、报 WARN。 */
static void test_f02d_cancel_after_write(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 0u };
    uint8_t tv[2] = { 1u, 0u }; /* 核对显示页0已写入 */

    uint16_t n;
    uint8_t ok = (uint8_t)FPM10A_ACK_OK;
    uint8_t nf = (uint8_t)FPM10A_ACK_NO_FINGER;

    g_case = "F02-D";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);

    feed("enroll 0");
    tick(10u); inject(sys, 17u);
    tick(10u); { uint8_t cl[80]; uint16_t cln = con_list(cl, t0, 2u, 0u); inject(cl, cln); }
    (void)n;
    tick(10u); inject(&ok, 1u);   /* GEN1 */
    tick(10u); inject(&ok, 1u);   /* IMG2TZ1 */
    tick(10u); inject(&nf, 1u);   /* WAIT_RELEASE */
    tick(10u); inject(&ok, 1u);   /* GEN2 */
    tick(10u); inject(&ok, 1u);   /* IMG2TZ2 */
    tick(10u); inject(&ok, 1u);   /* RegModel */
    tick(10u); { uint8_t cl[80]; uint16_t cln = con_list(cl, t0, 2u, 0u); inject(cl, cln); }
    tick(10u); /* 06 Store 已发（不注入写 ACK） */

    feed("cancel"); tick(10u); /* 写已发：转只读核对，发 1F */
    feed("cancel"); tick(10u); /* 已在核对：不再发第二次核对 */
    { uint8_t cl[80]; uint16_t cln = con_list(cl, tv, 2u, 1u); inject(cl, cln); }
    tick(10u); /* 核对完成 */

    CHECK(op_done());
    CHECK(count_cmd(0x06) == 1);       /* 原写只发 1 次 */
    CHECK(count_cmd(0x1F) == 3);       /* 初查 + 复查 + 取消后一次核对，无第二核对 */
    CHECK(out_has("WARN"));
}

/* =====================================================================
 * F03：抬指检测
 * ===================================================================== */

/* F03-1：始终按住（WAIT_RELEASE 持续 ACK_OK）→ 不进入第二次提取，超时不写。 */
static void test_f03_hold_no_release(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 0u };

    uint16_t n;
    uint8_t ok = (uint8_t)FPM10A_ACK_OK;
    int i;

    g_case = "F03-hold";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);

    feed("enroll 0");
    tick(10u); inject(sys, 17u);
    tick(10u); { uint8_t cl[80]; uint16_t cln = con_list(cl, t0, 2u, 0u); inject(cl, cln); }
    (void)n;
    tick(10u); inject(&ok, 1u);   /* GEN1 */
    tick(10u); inject(&ok, 1u);   /* IMG2TZ1 → 进入 WAIT_RELEASE */
    /* WAIT_RELEASE 持续 ACK_OK（手指仍在），直到超时 */
    for (i = 0; i < 8; i++)
    {
        tick(10u);
        inject(&ok, 1u);
        tick(10u);
    }
    pump(50u, 400);

    CHECK(op_done());
    CHECK(count_cmd(0x02) == 1);   /* 只做过 IMG2TZ1，无第二次提取 */
    CHECK(count_cmd(0x06) == 0);
    CHECK(out_has("FAIL"));
}

/* F03-2：连续取图失败 → 首次采集即超时失败，不写。 */
static void test_f03_img_fail(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 0u };

    uint8_t imgfail = (uint8_t)FPM10A_ACK_IMG_FAIL;
    int i;

    g_case = "F03-imgfail";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);

    feed("enroll 0");
    tick(10u); inject(sys, 17u);
    tick(10u); { uint8_t cl[80]; uint16_t cln = con_list(cl, t0, 2u, 0u); inject(cl, cln); }
    /* GEN1 连续取图失败 */
    for (i = 0; i < 6; i++)
    {
        tick(10u);
        inject(&imgfail, 1u);
        tick(10u);
    }
    pump(50u, 400);

    CHECK(op_done());
    CHECK(count_cmd(0x02) == 0);
    CHECK(count_cmd(0x06) == 0);
    CHECK(out_has("FAIL"));
}

/* F03-3：正常抬指后第二次按压，合并失败 → 不写 Store。 */
static void test_f03_merge_fail(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 0u };

    uint8_t ok = (uint8_t)FPM10A_ACK_OK;
    uint8_t nf = (uint8_t)FPM10A_ACK_NO_FINGER;
    uint8_t mf = (uint8_t)FPM10A_ACK_MERGE_FAIL;

    g_case = "F03-mergefail";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);

    feed("enroll 0");
    tick(10u); inject(sys, 17u);
    tick(10u); { uint8_t cl[80]; uint16_t cln = con_list(cl, t0, 2u, 0u); inject(cl, cln); }
    tick(10u); inject(&ok, 1u);   /* GEN1 */
    tick(10u); inject(&ok, 1u);   /* IMG2TZ1 */
    tick(10u); inject(&nf, 1u);   /* 抬指 */
    tick(10u); inject(&ok, 1u);   /* GEN2 */
    tick(10u); inject(&ok, 1u);   /* IMG2TZ2 */
    tick(10u); inject(&mf, 1u);   /* RegModel 合并失败 */
    pump(10u, 100);

    CHECK(op_done());
    CHECK(count_cmd(0x06) == 0);
    CHECK(out_has("FAIL"));
}

/* =====================================================================
 * F04：搜索页号范围校验（仅 [start,start+count) 且 < 容量 且 <= 999 可报匹配）
 * ===================================================================== */
static void run_match_case(uint16_t cap, uint16_t page, int expect_ok)
{
    uint8_t sys[17];
    uint8_t sc[5];
    uint16_t n;

    fp_reset();
    sys_para(sys, cap);
    add(0x0F, sys, 17u);
    add_ack(0x01, FPM10A_ACK_OK); /* GenImg */
    add_ack(0x02, FPM10A_ACK_OK); /* Img2Tz */
    n = search_ok(sc, page, 90u);
    add(0x04, sc, n);
    feed("match");
    pump(10u, 200);
    CHECK(op_done());
    if (expect_ok != 0)
    {
        CHECK(out_has("FP MATCH OK"));
        CHECK(g_m2_fp_last_page == (uint32_t)page);
    }
    else
    {
        CHECK(!out_has("FP MATCH OK"));
    }
}

static void test_f04_search_range(void)
{
    g_case = "F04-cap2";
    run_match_case(2u, 0u, 1);
    run_match_case(2u, 1u, 1);
    run_match_case(2u, 2u, 0);
    run_match_case(2u, 65535u, 0);
    g_case = "F04-cap1000";
    run_match_case(1000u, 999u, 1);
    run_match_case(1000u, 1000u, 0);
}

/* =====================================================================
 * F05：容量/索引一致性。空库校验、矛盾索引不得报 OK。
 * ===================================================================== */

/* 清库后表仍占用 → 不得 EMPTY OK。 */
static void test_f05_empty_inconsistent(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 0u, 0u };
    uint8_t tv[2] = { 1u, 1u }; /* 清库后仍占用 */
    uint8_t c[80];
    uint16_t n;
    uint8_t ok = (uint8_t)FPM10A_ACK_OK;

    g_case = "F05-empty-inconsistent";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);
    n = con_list(c, t0, 2u, 0u);
    add(0x1F, c, n);   /* 写前有效空表 */

    feed("empty");
    tick(10u); inject(sys, 17u);          /* 0F */
    tick(10u); inject(c, n);              /* 1F 写前索引 */
    tick(10u); inject(&ok, 1u);           /* 0D Empty ACK */
    tick(10u);                             /* 1F 核对已发 */
    n = con_list(c, tv, 2u, 2u);
    inject(c, n);
    tick(10u);

    pump(10u, 50);
    CHECK(op_done());
    CHECK(!out_has("FP EMPTY OK")); /* 矛盾索引不得报清空成功 */
}

/* =====================================================================
 * F06：地址/PID/长度校验。异址、错 PID、错误长度不得推进；正确帧只消费一次。
 * ===================================================================== */
static void test_f06_addr_pid_len(void)
{
    uint8_t sys[17];
    uint8_t ack_only[1];

    g_case = "F06";
    fp_reset();
    sys_para(sys, 2u);
    ack_only[0] = (uint8_t)FPM10A_ACK_OK;

    feed("info");
    tick(10u); /* 0F 已发 */

    /* 异址帧（123）带合法校验 → 不得推进 */
    inject_full(123u, FPM10A_PID_ACK, sys, 17u);
    tick(10u);
    CHECK(!out_has("FRAME") && !out_has("SYS OK") && (g_m2_fp_ok == g_base_ok));

    /* 错 PID（DATA）→ 不得推进 */
    inject_full(ACK_ADDR, FPM10A_PID_DATA, sys, 17u);
    tick(10u);
    CHECK(!out_has("SYS OK"));

    /* 错误长度（SYS 只 1 字节内容）→ 形状不符，不得推进 */
    inject_full(ACK_ADDR, FPM10A_PID_ACK, ack_only, 1u);
    tick(10u);
    CHECK(!out_has("SYS OK"));

    /* 正确帧 → SYS OK 一次 */
    inject(sys, 17u);
    tick(10u);
    CHECK(out_has("SYS OK"));

    /* 再来一个正确帧：空闲期，只计迟到，不再产生第二个 SYS OK */
    inject(sys, 17u);
    tick(10u);
    {
        int i, c = 0;
        for (i = 0; i < out_n; i++)
        {
            if (strstr(out_lines[i], "SYS OK") != NULL) c++;
        }
        CHECK(c == 1);
    }
}

/* =====================================================================
 * F07：Search 超时按处理时刻判定（1499 通过，1500/1610 超时），含回绕。
 * ===================================================================== */
static void run_search_timeout(uint32_t delay, int expect_ok, int wrap)
{
    uint8_t sys[17];
    uint8_t sc[5];
    uint16_t n;
    uint8_t ok = (uint8_t)FPM10A_ACK_OK;

    fp_reset();
    if (wrap != 0)
    {
        g_now = 0xFFFFFF00u;
    }
    sys_para(sys, 2u);

    feed("match");
    tick(10u); inject(sys, 17u);   /* 0F */
    tick(10u); inject(&ok, 1u);    /* GenImg */
    tick(10u); inject(&ok, 1u);    /* Img2Tz */
    tick(10u);                     /* Search 已发，记录 s_sent_at */
    n = search_ok(sc, 0u, 90u);
    inject(sc, n);
    tick(delay);                   /* 按 delay 推进后处理应答 */

    CHECK(op_done());
    if (expect_ok != 0)
    {
        CHECK(out_has("FP MATCH OK"));
    }
    else
    {
        CHECK(!out_has("FP MATCH OK"));
        CHECK(out_has("FAIL"));
    }
}

static void test_f07_search_timeout(void)
{
    g_case = "F07-1499";
    run_search_timeout(1499u, 1, 0);
    g_case = "F07-1500";
    run_search_timeout(1500u, 0, 0);
    g_case = "F07-1610";
    run_search_timeout(1610u, 0, 0);
    g_case = "F07-wrap1499";
    run_search_timeout(1499u, 1, 1);
}

/* =====================================================================
 * 保留回归：删除丢 ACK → 只读核对一次并报 WARN。
 * ===================================================================== */
static void test_delete_timeout_warn(void)
{
    uint8_t sys[17];
    uint8_t t0[2] = { 1u, 0u }; /* 页0占用 */
    uint8_t tv[2] = { 0u, 0u }; /* 删除后页0空闲 */
    uint8_t c[80];
    uint16_t n;

    g_case = "DEL-timeout";
    fp_reset();
    sys_para(sys, 2u);
    add(0x0F, sys, 17u);
    n = con_list(c, t0, 2u, 1u);
    add(0x1F, c, n);

    feed("delete 0");
    tick(10u); inject(sys, 17u);   /* 0F */
    tick(10u); inject(c, n);       /* 1F 写前：页0占用 */
    tick(10u);                     /* 0C 已发，丢写 ACK */
    tick(3000u);                   /* 超时 → 转只读核对，发 1F */
    { uint8_t cl[80]; uint16_t cln = con_list(cl, tv, 2u, 0u); inject(cl, cln); }
    tick(10u);

    pump(10u, 100);
    CHECK(op_done());
    CHECK(count_cmd(0x0C) == 1);   /* Delete 只发一次，不重发 */
    CHECK(count_cmd(0x1F) == 2);   /* 写前 + 核对 */
    CHECK(out_has("WARN"));
}

/* 连续两条写命令：第二条不得抢占（BUSY）。 */
static void test_second_write_cannot_preempt(void)
{
    uint8_t sys[17];

    g_case = "race-write";
    fp_reset();
    sys_para(sys, 2u);

    feed("enroll 0");
    tick(10u);         /* 0F 已发，正在执行 */
    feed("delete 1");  /* 忙碌期发第二条写 */
    tick(10u);
    CHECK(out_has("FP BUSY"));
    CHECK(count_cmd(0x0C) == 0); /* 第二条删除未启动 */
}

/* 终态回复在 SKIPPED_BUSY 下重试直到送达，可见终态不丢。 */
static void test_reply_retry_visible(void)
{
    uint8_t sys[17];

    g_case = "reply-retry";
    fp_reset();
    sys_para(sys, 2u);
    g_skip_left = 2; /* 前两次发送 BUSY，终态需重试送达 */

    feed("info");
    tick(10u);            /* 0F */
    inject(sys, 17u);
    tick(10u);            /* 处理 SYS → 终态挂起（被 skip） */
    tick(10u);            /* skip 第二次 */
    tick(10u);            /* 第三次送达 */
    pump(10u, 20);
    tick(10u);

    CHECK(out_has("SYS OK"));
}

static void test_paged_index(void)
{
    uint8_t sys[17];
    uint8_t first[33] = {0};
    uint8_t last[33] = {0};
    uint8_t occupied[33] = {0};
    uint8_t bad = 1u;
    int i;

    g_case = "cap300-list";
    sys_para(sys, 300u);
    fp_reset();
    add(0x0F, sys, 17u);
    add(0x1F, first, 33u);
    add(0x1F, last, 33u);
    feed("list");
    pump(10u, 30);
    CHECK(out_has("FP LIST OK count=0 used=0"));
    CHECK(tx_n == 3 && tx_pages[1] == 0u && tx_pages[2] == 1u);

    first[1] = 1u;
    first[32] = 0x80u;
    last[1] = 1u;
    last[6] = 0x18u;
    fp_reset();
    add(0x0F, sys, 17u);
    add(0x1F, first, 33u);
    add(0x1F, last, 33u);
    feed("list");
    pump(10u, 30);
    CHECK(out_has("count=4 used=4 pages=0,255,256,299 cap=300"));

    g_case = "cap300-blocked";
    for (i = 0; i < 5; i++)
    {
        fp_reset();
        add(0x0F, sys, 17u);
        add(0x1F, first, 33u);
        if (i == 0) add(0x1F, last, 33u);
        if (i == 1) add(0x1F, last, 32u);
        if (i == 2) add(0x1F, &bad, 1u);
        if (i == 3) add(0x1F, last, 33u);
        feed((i == 0) ? "enroll 299" : ((i == 3) ? "enroll 300" : "enroll 1"));
        pump(10u, 200);
        CHECK(op_done() && out_has("FP ENROLL FAIL"));
        CHECK(count_cmd(0x01) == 0 && count_cmd(0x06) == 0);
        CHECK(count_cmd(0x1F) == 2);
    }

    g_case = "cap300-enroll";
    for (i = 0; i < 3; i++)
    {
        fp_reset();
        memset(last, 0, sizeof(last));
        occupied[6] = 8u; /* 256 + 43 */
        add(0x0F, sys, 17u);
        add(0x1F, first, 33u);
        add(0x1F, last, 33u);
        add_ack(0x01, 0u);
        add_ack(0x02, 0u);
        add_ack(0x01, FPM10A_ACK_NO_FINGER);
        add_ack(0x01, 0u);
        add_ack(0x02, 0u);
        add_ack(0x05, 0u);
        add(0x1F, first, 33u);
        add(0x1F, (i == 1) ? occupied : last, 33u);
        add_ack(0x06, 0u);
        add(0x1F, (i == 2) ? last : first, 33u);
        add(0x1F, occupied, 33u);
        feed("enroll 299");
        pump(10u, 400);
        CHECK(op_done());
        CHECK(count_cmd(0x06) == ((i == 1) ? 0 : 1));
        CHECK(out_has("FP ENROLL OK page=299 count=3") == (i == 0));
        CHECK(count_cmd(0x1F) == ((i == 1) ? 4 : 6));
        if (i == 0)
        {
            CHECK(tx_pages[1] == 0 && tx_pages[2] == 1);
            CHECK(tx_pages[9] == 0 && tx_pages[10] == 1);
            CHECK(tx_pages[12] == 0 && tx_pages[13] == 1);
        }
    }

    g_case = "cap300-delete";
    for (i = 0; i < 2; i++)
    {
        int before;
        fp_reset();
        add(0x0F, sys, 17u);
        add(0x1F, first, 33u);
        add(0x1F, occupied, 33u);
        add_ack(0x0C, 0u);
        add(0x1F, first, 33u);
        if (i == 0) add(0x1F, last, 33u);
        feed("delete 299");
        pump(10u, 200);
        CHECK(op_done() && count_cmd(0x0C) == 1 && count_cmd(0x1F) == 4);
        CHECK(out_has("FP DEL OK page=299 count=2") == (i == 0));
        if (i == 1)
        {
            CHECK(out_has("FP DEL FAIL timeout"));
            before = tx_n;
            feed("enroll 299");
            tick(10u);
            CHECK(tx_n == before && out_has("unresolved write"));
            feed("list");
            tick(10u);
            CHECK(tx_n == before + 1 && tx_cmds[before] == 0x0F);
        }
    }

    g_case = "cap256";
    fp_reset();
    sys_para(sys, 256u);
    add(0x0F, sys, 17u);
    add(0x1F, first, 33u);
    feed("list");
    pump(10u, 30);
    CHECK(count_cmd(0x1F) == 1 && tx_pages[1] == 0u);
    CHECK(out_has("pages=0,255 cap=256"));

    g_case = "cap1000";
    fp_reset();
    sys_para(sys, 1000u);
    last[29] = 0x80u;
    add(0x0F, sys, 17u);
    for (i = 0; i < 4; i++) add(0x1F, last, 33u);
    feed("list");
    pump(10u, 30);
    CHECK(out_has("pages=231,487,743,999"));
    CHECK(tx_n == 5 && tx_pages[3] == 2u && tx_pages[4] == 3u);
}

int main(void)
{
    test_paged_index();
    test_f01c_enroll_ok();
    test_f01a_page_occupied();
    test_f01b_recheck_occupied();
    test_f02a_cancel_early();
    test_f02b_cancel_at_merge();
    test_f02c_cancel_at_recheck();
    test_f02d_cancel_after_write();
    test_f03_hold_no_release();
    test_f03_img_fail();
    test_f03_merge_fail();
    test_f04_search_range();
    test_f05_empty_inconsistent();
    test_f06_addr_pid_len();
    test_f07_search_timeout();
    test_delete_timeout_warn();
    test_second_write_cannot_preempt();
    test_reply_retry_visible();

    printf("test_m2_finger: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}