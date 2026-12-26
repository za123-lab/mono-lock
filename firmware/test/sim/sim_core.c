/*
 * SIM-1 固件命令行模拟器核心实现（主机侧，gcc）。
 *
 * 复用真实固件：直接链接 firmware/src/app/lock_integ.c（-DLOCK_INTEG）与全部纯 C
 * 裁决模块；本文件只提供 BSP/总线/指纹/RTOS/串口/声光的替身实现，并按 10 ms 步进
 * 调用 lock_integ_loop()。见 sim_core.h 与 docs/27 §2。
 */
#include <stdio.h>
#include <string.h>
#include <stddef.h>

#include "sim_core.h"

/* 替身头文件（须排在正式 include 之前，构建脚本已保证） */
#include "h1_io.h"
#include "rtos_app.h"
#include "bsp_keypad.h"
#include "bus_spi.h"
#include "rc522.h"
#include "fp_auth.h"
#include "bsp_rgb.h"
#include "bsp_hall.h"
#include "bsp_usart6_tx.h"

/* 真实固件头文件 */
#include "lock_integ.h"
#include "lock_auth.h"
#include "hall_sensor.h"
#include "tts_catalog.h"
#include "lock_access.h"

/* ------------------------------------------------------------------ */
/* 引擎状态                                                            */
/* ------------------------------------------------------------------ */

static uint32_t g_loopn = 0u;   /* 传给 lock_integ_loop 的循环序号 */
static uint32_t g_now = 0u;     /* 模拟毫秒时基（每步 +10） */
static uint32_t g_rem = 0u;     /* 不足 10 ms 的余数 */

static uint16_t g_key_mask = 0u;   /* 注入的键盘触点掩码 */
static uint8_t  g_door_raw = 0u;   /* 注入霍尔电平：0=near(开门) 1=far(关门) */
static int      g_beep_on = 0;     /* 蜂鸣器当前电平 */
static uint8_t  g_rgb_bits = 0u;   /* 当前 RGB 逻辑位 */
static uint8_t  g_rgb_last_color = 0u; /* 最近一次非零颜色（用于去抖事件） */
static int      g_last_voice = -1; /* 最近 TTS 提示号 */
static uint32_t g_unlock_notify = 0u; /* rtos_app_notify_unlock 次数 */
static int g_notify_fail = 0;         /* 1=模拟通知入队失败（返回 0，不增加 g_unlock_notify） */
static int      g_fp_pending = 0;  /* 指纹替身一次性结论 */
static uint16_t g_fp_page = FP_AUTH_PAGE_NONE; /* 指纹替身一次性命中页号 */

/* 指纹模块管理替身（主机）：模拟模块页占用表与双采录入/删除终态。 */
static uint8_t  g_sim_fp_used[FP_ADMIN_BITS_MAX];
static uint8_t  g_sim_fp_admin_active;
static uint8_t  g_sim_fp_admin_op;      /* 0=enroll 1=delete */
static uint8_t  g_sim_fp_admin_mode;    /* 0=OK 1=FAIL */
static uint16_t g_sim_fp_admin_page;
static uint32_t g_sim_fp_admin_start;
static uint32_t g_sim_fp_admin_deadline;
static uint32_t g_sim_fp_admin_delay;
static uint8_t  g_sim_fp_admin_cancel;
static uint8_t  g_sim_fp_admin_bits[FP_ADMIN_BITS_MAX];
static uint16_t g_sim_fp_admin_bits_len;

/* 主机管理会话守卫替身（仅 SIM；整机默认不绑定任何守卫）。 */
static uint8_t  g_sim_guard_bound;
static uint32_t g_sim_guard_session;
static uint32_t g_sim_guard_mask;

static int sim_admin_guard(void *ctx, uint32_t session_id, uint8_t op)
{
    (void)ctx;
    if (g_sim_guard_bound == 0u) { return 0; }
    if (session_id != g_sim_guard_session) { return 0; }
    if (op == 0u || op > 31u) { return 0; }
    return ((g_sim_guard_mask & (1u << op)) != 0u) ? 1 : 0;
}

void sim_admin_unbind(void)
{
    g_sim_guard_bound = 0u;
    g_sim_guard_session = 0u;
    g_sim_guard_mask = 0u;
    lock_integ_bind_admin_guard(NULL, NULL);
}

void sim_admin_bind_stub_mask(uint32_t session_id, uint32_t op_mask)
{
    g_sim_guard_bound = 1u;
    g_sim_guard_session = session_id;
    g_sim_guard_mask = op_mask;
    lock_integ_bind_admin_guard(sim_admin_guard, NULL);
}

void sim_admin_bind_stub(uint32_t session_id)
{
    sim_admin_bind_stub_mask(session_id, 0x7Eu); /* bit1..bit6：全部管理操作 */
}

static void sim_fp_bits_set(uint16_t page, int used)
{
    if (page > 999u) { return; }
    if (used != 0)
    {
        g_sim_fp_used[page / 8u] = (uint8_t)(g_sim_fp_used[page / 8u] | (uint8_t)(1u << (page % 8u)));
    }
    else
    {
        g_sim_fp_used[page / 8u] = (uint8_t)(g_sim_fp_used[page / 8u] & (uint8_t)~(1u << (page % 8u)));
    }
}

static int sim_fp_bits_get(uint16_t page)
{
    if (page > 999u) { return 0; }
    return ((g_sim_fp_used[page / 8u] >> (page % 8u)) & 1u) != 0u ? 1 : 0;
}

void sim_fp_module_set_used(uint16_t page, int used) { sim_fp_bits_set(page, used); }
int sim_fp_module_is_used(uint16_t page) { return sim_fp_bits_get(page); }
void sim_fp_admin_set_mode(int mode) { g_sim_fp_admin_mode = (mode != 0) ? 1u : 0u; }
void sim_fp_admin_set_delay(uint32_t ms) { g_sim_fp_admin_delay = ms; }

static int sim_fp_admin_bits_get(uint16_t page)
{
    if ((g_sim_fp_admin_bits_len == 0u) || (page >= (uint16_t)(g_sim_fp_admin_bits_len * 8u)))
    {
        return 0;
    }
    return ((g_sim_fp_admin_bits[page / 8u] >> (page % 8u)) & 1u) != 0u ? 1 : 0;
}

static uint8_t  g_card_present = 0u;
static uint8_t  g_card_uid[10];
static uint8_t  g_card_len = 0u;

static uint32_t g_seq = 0u;        /* JSON 行序（每次 reset 归零，保证可复现） */

/* 主机侧 02 lock_access 存储后端（内存模拟持久化；可关闭/注入写失败/损坏，
 * 用于整机回归持久化就绪、失败关闭与重启恢复；不写目标板任何介质）。 */
#define SIM_STORE_CAP 65536u
static char     g_store_buf[SIM_STORE_CAP + 1u];
static uint32_t g_store_len = 0u;
static uint8_t  g_store_valid = 0u;
static uint8_t  g_store_enabled = 1u;
static uint8_t  g_store_fail = 0u;

static int sim_store_read(void *ctx, char *buf, uint32_t cap, uint32_t *out_len)
{
    (void)ctx;
    if (g_store_valid == 0u) { return LOCK_ACCESS_STORE_NOTFOUND; }
    if ((buf == NULL) || (cap <= g_store_len)) { return LOCK_ACCESS_STORE_ERR; }
    memcpy(buf, g_store_buf, g_store_len);
    buf[g_store_len] = '\0';
    if (out_len != NULL) { *out_len = g_store_len; }
    return LOCK_ACCESS_STORE_OK;
}

static int sim_store_write(void *ctx, const char *buf, uint32_t len)
{
    (void)ctx;
    if ((g_store_fail != 0u) || (buf == NULL) || (len > SIM_STORE_CAP))
    {
        return LOCK_ACCESS_STORE_ERR;
    }
    memcpy(g_store_buf, buf, len);
    g_store_buf[len] = '\0';
    g_store_len = len;
    g_store_valid = 1u;
    return 0;
}

static const lock_access_store_t g_sim_store = { sim_store_read, sim_store_write, NULL };

void sim_store_set_enabled(int enabled)
{
    g_store_enabled = (enabled != 0) ? 1u : 0u;
}

void sim_fail_unlock_notify(int fail)
{
    g_notify_fail = (fail != 0) ? 1 : 0;
}

void sim_store_fail_writes(int fail)
{
    g_store_fail = (fail != 0) ? 1u : 0u;
}

void sim_store_corrupt(void)
{
    static const char bad[] = "CORRUPT\r\n";

    memcpy(g_store_buf, bad, sizeof(bad) - 1u);
    g_store_len = (uint32_t)(sizeof(bad) - 1u);
    g_store_valid = 1u;
}

/* 串口日志（供“日志不含 PIN”断言） */
static char   g_uart_log[8192];
static size_t g_uart_len = 0u;

/* 事件队列 */
typedef struct
{
    char kind[12];
    char detail[28];
    sim_snapshot_t snap;
} sim_event_t;

#define SIM_EV_MAX 2048
static sim_event_t g_ev[SIM_EV_MAX];
static int g_evn = 0;

/* ------------------------------------------------------------------ */
/* 名称映射与快照                                                      */
/* ------------------------------------------------------------------ */

static const char *auth_name(uint32_t s)
{
    switch (s)
    {
    case 0u: return "IDLE";
    case 1u: return "UNLOCKED";
    case 2u: return "DENIED";
    case 3u: return "LOCKOUT";
    default: return "?";
    }
}

static const char *door_name(int d)
{
    if (d < 0) { return "unknown"; }
    return (d == 1) ? "closed" : "open";
}

static const char *color_name(uint8_t bits)
{
    switch (bits & 0x07u)
    {
    case 0u: return "off";
    case 1u: return "red";
    case 2u: return "green";
    case 4u: return "blue";
    case 3u: return "yellow";
    case 6u: return "cyan";
    case 5u: return "magenta";
    case 7u: return "white";
    default: return "off";
    }
}

void sim_snapshot(sim_snapshot_t *out)
{
    lock_auth_t a;
    hall_sensor_t h;

    if (out == NULL) { return; }
    memset(&a, 0, sizeof(a));
    memset(&h, 0, sizeof(h));
    lock_integ_debug_snapshot(&a, &h);

    out->seq = g_seq;
    out->now_ms = g_now;
    out->auth_state = (uint32_t)a.state;
    out->fail_count = (uint32_t)a.fail_count;
    out->deadline_ms = a.deadline_ms;
    out->unlock_notify = g_unlock_notify;
    out->attempts = g_integ_attempts;
    out->deny = g_integ_deny;
    out->ok = g_integ_ok;
    /* 演示约定：磁铁靠近=开门（door=0），远离=关门（door=1）。 */
    if (h.state == HALL_STATE_UNKNOWN) { out->door = -1; }
    else if (h.state == HALL_STATE_NEAR) { out->door = 0; }
    else { out->door = 1; }
    out->beep_on = g_beep_on;
    out->rgb_bits = g_rgb_bits;
    out->last_voice = g_last_voice;
    {
        uint16_t pg = lock_integ_last_finger_page();
        out->last_fp_page = (pg == (uint16_t)FP_AUTH_PAGE_NONE) ? -1 : (int)pg;
    }
}

uint32_t sim_now_ms(void)
{
    return g_now;
}

/* ---- 只读观测（05 事件回放联调与对账用；不改变裁决逻辑） ---- */
uint32_t sim_unlock_notify_count(void)
{
    return g_unlock_notify;
}

int sim_auth_locked_out(void)
{
    lock_auth_t a;

    memset(&a, 0, sizeof(a));
    lock_integ_debug_snapshot(&a, NULL);
    return lock_auth_is_locked_out(&a);
}

/* ------------------------------------------------------------------ */
/* JSON 输出                                                           */
/* ------------------------------------------------------------------ */

static void sim_print_line(const char *cmd, const char *event, const char *detail,
                           const sim_snapshot_t *s)
{
    uint32_t sid = ++g_seq;

    printf("{\"seq\":%lu,\"nowMs\":%lu,\"source\":\"firmware-host\","
           "\"cmd\":\"%s\",\"event\":\"%s\",\"detail\":\"%s\","
           "\"authState\":\"%s\",\"authCode\":%lu,\"failCount\":%lu,"
           "\"unlockCount\":%lu,\"attempts\":%lu,\"denyCount\":%lu,\"okCount\":%lu,"
           "\"deadlineMs\":%lu,\"door\":\"%s\",\"beep\":\"%s\","
           "\"rgb\":\"%s\",\"rgbBits\":%u,\"voice\":%d,\"lastFpPage\":%d}\n",
           (unsigned long)sid, (unsigned long)s->now_ms, cmd, event, detail,
           auth_name(s->auth_state), (unsigned long)s->auth_state,
           (unsigned long)s->fail_count, (unsigned long)s->unlock_notify,
           (unsigned long)s->attempts, (unsigned long)s->deny, (unsigned long)s->ok,
           (unsigned long)s->deadline_ms, door_name(s->door),
           s->beep_on ? "on" : "off", color_name(s->rgb_bits),
           (unsigned)s->rgb_bits, s->last_voice, s->last_fp_page);
}

void sim_print_status(void)
{
    sim_snapshot_t s;
    sim_snapshot(&s);
    sim_print_line("status", "snapshot", "", &s);
}

static void sim_enqueue(const char *kind, const char *detail)
{
    sim_event_t *e;

    if (g_evn >= SIM_EV_MAX) { return; }
    e = &g_ev[g_evn++];
    memset(e, 0, sizeof(*e));
    (void)snprintf(e->kind, sizeof(e->kind), "%s", kind);
    (void)snprintf(e->detail, sizeof(e->detail), "%s", detail);
    sim_snapshot(&e->snap);
}

void sim_flush_events(void)
{
    int i;

    for (i = 0; i < g_evn; i++)
    {
        sim_print_line("", g_ev[i].kind, g_ev[i].detail, &g_ev[i].snap);
    }
    g_evn = 0;
}

/* ------------------------------------------------------------------ */
/* 时间推进                                                            */
/* ------------------------------------------------------------------ */

static void sim_step_once(void)
{
    sim_snapshot_t before;
    sim_snapshot_t after;

    sim_snapshot(&before);
    g_loopn++;
    g_now += 10u;
    lock_integ_loop(g_loopn, g_now);
    sim_snapshot(&after);

    if (after.auth_state != before.auth_state)
    {
        sim_enqueue("auth", auth_name(after.auth_state));
    }
    if (after.door != before.door)
    {
        sim_enqueue("door", door_name(after.door));
    }
}

void sim_advance_ms(uint32_t ms)
{
    g_rem += ms;
    while (g_rem >= 10u)
    {
        sim_step_once();
        g_rem -= 10u;
    }
}

/* ------------------------------------------------------------------ */
/* 输入注入                                                            */
/* ------------------------------------------------------------------ */

static uint16_t key_bit(char t)
{
    switch (t)
    {
    case '1': return (uint16_t)(1u << 0);
    case '2': return (uint16_t)(1u << 1);
    case '3': return (uint16_t)(1u << 2);
    case 'A': case 'a': return (uint16_t)(1u << 3);
    case '4': return (uint16_t)(1u << 4);
    case '5': return (uint16_t)(1u << 5);
    case '6': return (uint16_t)(1u << 6);
    case 'B': case 'b': return (uint16_t)(1u << 7);
    case '7': return (uint16_t)(1u << 8);
    case '8': return (uint16_t)(1u << 9);
    case '9': return (uint16_t)(1u << 10);
    case 'C': case 'c': return (uint16_t)(1u << 11);
    case '*': return (uint16_t)(1u << 12);
    case '0': return (uint16_t)(1u << 13);
    case '#': return (uint16_t)(1u << 14);
    case 'D': case 'd': return (uint16_t)(1u << 15);
    default: return 0u;
    }
}

void sim_set_key_mask(uint16_t mask)
{
    g_key_mask = mask;
}

void sim_press_key(char token)
{
    g_key_mask = key_bit(token);
}

void sim_release_all(void)
{
    g_key_mask = 0u;
}

void sim_type_digits(const char *digits)
{
    const char *p;

    if (digits == NULL) { return; }
    for (p = digits; *p != '\0'; p++)
    {
        sim_press_key(*p);
        sim_advance_ms(40u);   /* >= 3 帧消抖，产生 PRESS */
        sim_release_all();
        sim_advance_ms(40u);   /* 归零并产生 RELEASE */
    }
}

void sim_press_hash(void)
{
    sim_press_key('#');
    sim_advance_ms(40u);
    sim_release_all();
    sim_advance_ms(40u);
}

void sim_card_present(const uint8_t *uid, uint8_t len)
{
    if (len > (uint8_t)sizeof(g_card_uid)) { len = (uint8_t)sizeof(g_card_uid); }
    g_card_present = 1u;
    g_card_len = len;
    memset(g_card_uid, 0, sizeof(g_card_uid));
    if ((uid != NULL) && (len > 0u)) { memcpy(g_card_uid, uid, len); }
}

void sim_card_remove(void)
{
    g_card_present = 0u;
    g_card_len = 0u;
    memset(g_card_uid, 0, sizeof(g_card_uid));
}

void sim_finger(int result)
{
    sim_finger_page(result, (result == (int)FP_AUTH_OK) ? 0u : (uint16_t)FP_AUTH_PAGE_NONE);
}

void sim_finger_page(int result, uint16_t page)
{
    g_fp_pending = result;
    g_fp_page = (result == FP_AUTH_OK) ? page : (uint16_t)FP_AUTH_PAGE_NONE;
}

void sim_door_raw(uint8_t raw)
{
    g_door_raw = (raw != 0u) ? 1u : 0u;
}

int sim_uart_log_contains(const char *needle)
{
    if (needle == NULL) { return 0; }
    return (strstr(g_uart_log, needle) != NULL) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* 替身实现：BSP / Bus / 指纹 / RTOS / 串口 / 声光                       */
/* ------------------------------------------------------------------ */

void bsp_keypad_init(void) { g_key_mask = 0u; }
uint16_t bsp_keypad_scan(void) { return g_key_mask; }

void bsp_hall_init(void) { g_door_raw = 0u; }
uint8_t bsp_hall_read(void) { return g_door_raw; }

void bsp_rgb_init(void) { g_rgb_bits = 0u; g_rgb_last_color = 0u; }
void bsp_rgb_show_bits(uint8_t bits)
{
    g_rgb_bits = bits;
    if ((bits != 0u) && (bits != g_rgb_last_color))
    {
        g_rgb_last_color = bits;
        sim_enqueue("rgb", color_name(bits));
    }
}

void bsp_beep_set(int on)
{
    int v = (on != 0) ? 1 : 0;
    if (v != g_beep_on)
    {
        g_beep_on = v;
        sim_enqueue("beep", v ? "on" : "off");
    }
}

int rtos_app_notify_unlock(uint32_t src)
{
    (void)src;
    if (g_notify_fail != 0) { return 0; }
    g_unlock_notify++;
    sim_enqueue("unlock", "notify");
    return 1;
}

/* 指纹替身：一次性结论 + 命中页号，取走即清。 */
volatile uint32_t g_fp_auth_capacity;

void fp_auth_init(void)
{
    g_fp_pending = FP_AUTH_NONE;
    g_fp_page = FP_AUTH_PAGE_NONE;
    g_fp_auth_capacity = 300u; /* 演示容量，与 FPM10A 常见值一致；不参与裁决 */
    g_sim_fp_admin_active = 0u;
    g_sim_fp_admin_cancel = 0u;
    g_sim_fp_admin_page = FP_AUTH_PAGE_NONE;
}

int fp_auth_poll_page(uint32_t now_ms, uint16_t *page_out)
{
    int r = g_fp_pending;
    (void)now_ms;
    if (g_sim_fp_admin_active != 0u)
    {
        if (page_out != NULL) { *page_out = (uint16_t)FP_AUTH_PAGE_NONE; }
        return FP_AUTH_NONE; /* 管理操作占用期间不产生认证结论 */
    }
    if (page_out != NULL)
    {
        *page_out = (r == FP_AUTH_OK) ? g_fp_page : (uint16_t)FP_AUTH_PAGE_NONE;
    }
    g_fp_pending = FP_AUTH_NONE;
    g_fp_page = FP_AUTH_PAGE_NONE;
    return r;
}

int fp_auth_poll(uint32_t now_ms)
{
    return fp_auth_poll_page(now_ms, NULL);
}

/* ---- 指纹管理替身：模拟双采录入选空闲页 / 指定页删除 ---- */

int fp_auth_admin_active(void)
{
    return (g_sim_fp_admin_active != 0u) ? 1 : 0;
}

uint8_t fp_auth_admin_stage(void)
{
    if (g_sim_fp_admin_active == 0u) { return 0u; }
    return (g_sim_fp_admin_op == 0u) ? 3u : 9u;
}

void fp_auth_admin_cancel(void)
{
    if (g_sim_fp_admin_active != 0u) { g_sim_fp_admin_cancel = 1u; }
}

int fp_auth_admin_enroll_begin(const uint8_t *occupied_bits, uint16_t bits_len,
                               uint32_t now_ms, uint32_t timeout_ms)
{
    if (g_sim_fp_admin_active != 0u) { return FP_ADMIN_ERR_BUSY; }
    if (bits_len > FP_ADMIN_BITS_MAX) { return FP_ADMIN_ERR_ARG; }
    if ((occupied_bits == NULL) && (bits_len != 0u)) { return FP_ADMIN_ERR_ARG; }
    g_sim_fp_admin_active = 1u;
    g_sim_fp_admin_op = 0u;
    g_sim_fp_admin_page = FP_AUTH_PAGE_NONE;
    g_sim_fp_admin_start = now_ms;
    g_sim_fp_admin_deadline = now_ms + ((timeout_ms == 0u) ? 30000u : timeout_ms);
    g_sim_fp_admin_cancel = 0u;
    g_sim_fp_admin_bits_len = bits_len;
    memset(g_sim_fp_admin_bits, 0, sizeof(g_sim_fp_admin_bits));
    if ((occupied_bits != NULL) && (bits_len > 0u))
    {
        memcpy(g_sim_fp_admin_bits, occupied_bits, bits_len);
    }
    return 0;
}

int fp_auth_admin_enroll_poll(uint32_t now_ms, uint16_t *page_out)
{
    if (page_out != NULL) { *page_out = (uint16_t)FP_AUTH_PAGE_NONE; }
    if ((g_sim_fp_admin_active == 0u) || (g_sim_fp_admin_op != 0u)) { return FP_ADMIN_FAIL; }
    if (g_sim_fp_admin_cancel != 0u)
    {
        g_sim_fp_admin_active = 0u;
        g_sim_fp_admin_cancel = 0u;
        return FP_ADMIN_CANCELLED;
    }
    if ((uint32_t)(now_ms - g_sim_fp_admin_start) >= g_sim_fp_admin_delay)
    {
        if (g_sim_fp_admin_mode != 0u)
        {
            g_sim_fp_admin_active = 0u;
            return FP_ADMIN_FAIL;
        }
        {
            uint16_t p;
            uint16_t chosen = FP_AUTH_PAGE_NONE;
            for (p = 0u; p < 300u; p++)
            {
                if ((sim_fp_bits_get(p) == 0) && (sim_fp_admin_bits_get(p) == 0))
                {
                    chosen = p;
                    break;
                }
            }
            if (chosen == (uint16_t)FP_AUTH_PAGE_NONE)
            {
                g_sim_fp_admin_active = 0u;
                return FP_ADMIN_FAIL;
            }
            sim_fp_bits_set(chosen, 1);
            g_sim_fp_admin_page = chosen;
            g_sim_fp_admin_active = 0u;
            if (page_out != NULL) { *page_out = chosen; }
            return FP_ADMIN_OK;
        }
    }
    if ((int32_t)(now_ms - g_sim_fp_admin_deadline) >= 0)
    {
        g_sim_fp_admin_active = 0u;
        return FP_ADMIN_TIMEOUT;
    }
    return FP_ADMIN_BUSY;
}

int fp_auth_admin_delete_begin(uint16_t page, uint32_t now_ms, uint32_t timeout_ms)
{
    if (g_sim_fp_admin_active != 0u) { return FP_ADMIN_ERR_BUSY; }
    if (page > 999u) { return FP_ADMIN_ERR_ARG; }
    g_sim_fp_admin_active = 1u;
    g_sim_fp_admin_op = 1u;
    g_sim_fp_admin_page = page;
    g_sim_fp_admin_start = now_ms;
    g_sim_fp_admin_deadline = now_ms + ((timeout_ms == 0u) ? 30000u : timeout_ms);
    g_sim_fp_admin_cancel = 0u;
    return 0;
}

int fp_auth_admin_delete_poll(uint32_t now_ms)
{
    if ((g_sim_fp_admin_active == 0u) || (g_sim_fp_admin_op != 1u)) { return FP_ADMIN_FAIL; }
    if (g_sim_fp_admin_cancel != 0u)
    {
        g_sim_fp_admin_active = 0u;
        g_sim_fp_admin_cancel = 0u;
        return FP_ADMIN_CANCELLED;
    }
    if ((uint32_t)(now_ms - g_sim_fp_admin_start) >= g_sim_fp_admin_delay)
    {
        g_sim_fp_admin_active = 0u;
        if (g_sim_fp_admin_mode != 0u) { return FP_ADMIN_FAIL; }
        if (sim_fp_bits_get(g_sim_fp_admin_page) == 0) { return FP_ADMIN_FAIL; }
        sim_fp_bits_set(g_sim_fp_admin_page, 0);
        return FP_ADMIN_OK;
    }
    if ((int32_t)(now_ms - g_sim_fp_admin_deadline) >= 0)
    {
        g_sim_fp_admin_active = 0u;
        return FP_ADMIN_TIMEOUT;
    }
    return FP_ADMIN_BUSY;
}

/* 总线替身：仅实现读卡 UID。 */
int bus_spi_submit(bus_req_t *req, uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (req == NULL) { return (int)BUS_SPI_ERR_ARG; }
    if (req->op == BUS_OP_RFID_READ_UID)
    {
        if ((g_card_present != 0u) && (g_card_len > 0u))
        {
            req->rc = (int32_t)RC522_OK;
            req->uid_len = g_card_len;
            memset(req->uid, 0, sizeof(req->uid));
            memcpy(req->uid, g_card_uid, g_card_len);
        }
        else
        {
            req->rc = (int32_t)RC522_ERR_TIMEOUT;
            req->uid_len = 0u;
        }
        return (int)BUS_SPI_OK;
    }
    req->rc = (int32_t)RC522_ERR_ARG;
    return (int)BUS_SPI_OK;
}

/* TTS 替身：按固定提示目录反查语音编号并记录，不发声。 */
void bsp_usart6_tx_init(void) { }

int bsp_usart6_tx_send(const uint8_t *data, uint32_t len)
{
    int id;
    char buf[16];

    for (id = 1; id < (int)TTS_ID_COUNT; id++)
    {
        const tts_catalog_entry_t *e = tts_catalog_lookup((uint8_t)id);
        if ((e != NULL) && ((uint32_t)e->len == len) && (data != NULL) &&
            (memcmp(e->payload, data, len) == 0))
        {
            break;
        }
    }
    if (id >= (int)TTS_ID_COUNT) { id = -1; }
    g_last_voice = id;
    (void)snprintf(buf, sizeof(buf), "%d", id);
    sim_enqueue("voice", buf);
    return 0;
}

/* 串口替身：把真实 lock_integ 的脱敏报告行记入日志/诊断，并解析认证尝试行。 */
static void sim_uart_append(const char *s, size_t n)
{
    if (n >= sizeof(g_uart_log))
    {
        n = sizeof(g_uart_log) - 1u;
    }
    if (g_uart_len + n >= sizeof(g_uart_log))
    {
        g_uart_len = 0u; /* 简单回卷：保留最近内容 */
    }
    memcpy(&g_uart_log[g_uart_len], s, n);
    g_uart_len += n;
    g_uart_log[g_uart_len] = '\0';
}

bsp_uart1_tx_result_t bsp_uart1_send_heartbeat(const uint8_t *data, uint32_t len)
{
    char buf[128];
    size_t n;

    if ((data == NULL) || (len == 0u)) { return BSP_UART1_TX_FAILED; }
    n = (len < (uint32_t)(sizeof(buf) - 1u)) ? (size_t)len : (sizeof(buf) - 1u);
    memcpy(buf, data, n);
    buf[n] = '\0';
    sim_uart_append(buf, n);

    /* 状态行 "IS ..." 每秒一条，不逐条回显，避免噪声。 */
    if (strncmp(buf, "IS ", 3u) != 0)
    {
        fprintf(stderr, "[uart] %s", buf);
        if ((n == 0u) || (buf[n - 1u] != '\n')) { fprintf(stderr, "\n"); }
    }

    /* 认证尝试行 "IA m=P ok=1 fail=.. st=.." -> attempt 事件。 */
    if (strncmp(buf, "IA m=", 5u) == 0)
    {
        char detail[16];
        char okch = '0';
        const char *okp = strstr(buf, "ok=");
        if (okp != NULL) { okch = okp[3]; }
        (void)snprintf(detail, sizeof(detail), "%c:%c", buf[5], okch);
        sim_enqueue("attempt", detail);
    }
    return BSP_UART1_TX_ACCEPTED;
}

/* ------------------------------------------------------------------ */
/* 重置                                                                */
/* ------------------------------------------------------------------ */

static void sim_reset_internal(int keep_store)
{
    g_loopn = 0u;
    g_now = 0u;
    g_rem = 0u;
    g_key_mask = 0u;
    g_door_raw = 0u;
    g_beep_on = 0;
    g_rgb_bits = 0u;
    g_rgb_last_color = 0u;
    g_last_voice = -1;
    g_unlock_notify = 0u;
    g_notify_fail = 0;
    g_fp_pending = FP_AUTH_NONE;
    g_fp_page = FP_AUTH_PAGE_NONE;
    g_sim_fp_admin_active = 0u;
    g_sim_fp_admin_cancel = 0u;
    g_sim_fp_admin_mode = 0u;
    g_sim_fp_admin_delay = 0u;
    g_sim_fp_admin_bits_len = 0u;
    memset(g_sim_fp_admin_bits, 0, sizeof(g_sim_fp_admin_bits));
    sim_admin_unbind(); /* 每个场景/重启默认无管理守卫；需显式绑定替身会话 */
    g_card_present = 0u;
    g_card_len = 0u;
    memset(g_card_uid, 0, sizeof(g_card_uid));
    g_seq = 0u;
    g_uart_len = 0u;
    g_uart_log[0] = '\0';
    g_evn = 0;
    g_fp_auth_capacity = 0u;

    /* 归零 lock_integ.c 的诊断累计计数，保证每个场景/每次运行从同一起点出发。 */
    g_integ_inited = 0u;
    g_integ_attempts = 0u;
    g_integ_ok = 0u;
    g_integ_deny = 0u;

    if (keep_store == 0)
    {
        g_store_valid = 0u;
        g_store_len = 0u;
        g_store_buf[0] = '\0';
        memset(g_sim_fp_used, 0, sizeof(g_sim_fp_used));
        sim_fp_bits_set(0u, 1); /* 演示初始：模块内仅页 0 有模板 */
    }
    lock_integ_set_access_store((g_store_enabled != 0u) ? &g_sim_store : NULL);

    /* 推进到 READY：lock_integ 在 loopn==20（约 200 ms）完成初始化。 */
    sim_advance_ms(200u);
}

void sim_reset(void)
{
    sim_reset_internal(0);
}

void sim_reboot(void)
{
    sim_reset_internal(1);
}
