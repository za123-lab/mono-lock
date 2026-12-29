#ifdef LOCK_INTEG
/*
 * P0 离线整机集成编排实现（仅 LOCK_INTEG 构建）。说明见 lock_integ.h。
 *
 * 组织：Input 任务每 10 ms 调 lock_integ_loop()，内部各外设均为非阻塞：
 *   - 键盘：物理扫描 + 消抖 + PIN 输入状态机；SUBMIT 交 03 策略/02 verifier 裁决；
 *   - 指纹：fp_auth_poll_page 非阻塞状态机，命中页号经 02 lock_access_fp_lookup 查权限；
 *   - RFID：每 5 个 tick（50 ms）经 Bus 任务读一次卡，02 lock_access_card_authorize 授权；
 *   - 霍尔：每 tick 读一次，30 ms 去抖；门态交 04 lock_alert_port（靠近=开门、远离=关门）；
 *   - 输出：04 仲裁声光（锁定/久开优先），其余按认证状态显示，串口输出脱敏事件行。
 * 三种认证共用 lock_auth 裁决；开锁经 rtos_app_notify_unlock 交给 Lock 任务（5 s 自动回锁）。
 *
 * 权限单一事实来源（整改 R2）：卡/指纹/普通 PIN 一律以 02/03 模块结论为准；
 * NULL store 仅作演示（不能报持久化成功；不签发临时码、不核销有限次临时码）；
 * 任何存储失败/策略加载失败按 fail-closed 拒绝，未知身份不得视为已授权。
 */
#include <stddef.h>
#include <string.h>
#include "h1_io.h"
#include "rtos_app.h"
#include "bsp_keypad.h"
#include "keypad_matrix.h"
#include "key_input.h"
#include "lock_auth.h"
#include "fp_auth.h"
#include "bus_spi.h"
#include "rc522.h"
#include "rfid_card.h"
#include "bsp_rgb.h"
#include "rgb_indicator.h"
#include "bsp_hall.h"
#include "hall_sensor.h"
#include "tts_catalog.h"
#include "bsp_usart6_tx.h"
#include "beep_timer.h"
#include "lock_integ.h"
#include "lock_access.h"        /* 02：人员/卡/指纹页/临时码策略与持久化权威 */
#include "lock_pin_policy.h"    /* 03：临时码与虚位策略裁决 */
#include "lock_pin_bridge.h"    /* 03：02×03 策略适配（先落盘核销再授权） */
#include "lock_alert.h"         /* 04：门久开/异常锁定/勿扰状态机 */
#include "lock_alert_port.h"    /* 04：整机适配层（门态/时间/声光仲裁/事件出口） */
#include "lock_event_window.h"  /* 05：离线认证事件窗口（仅认证事件） */

#define INTEG_INIT_LOOP       20U    /* 启动约 200 ms 后初始化外设（与其它 M2 镜像一致） */
#define INTEG_RFID_PERIOD     5U     /* 每 5×10 ms = 50 ms 读一次卡 */
#define INTEG_RFID_TIMEOUT_MS 150U   /* 单次 Bus 事务等待上限（正常 <50 ms） */
#define INTEG_HALL_NEAR_LEVEL 0U     /* 靠近=低电平（与 M2_HALL 实板一致）；演示语义：靠近=开门 */
#define INTEG_HALL_DEBOUNCE   30U    /* 30 ms 三帧去抖 */

#define INTEG_ALERT_RGB_PERIOD_MS 600U /* 04 红灯沿用既有 600 ms 闪烁周期 */
#define INTEG_YELLOW_HALF_MS      300U /* 04 久开黄灯：600 ms 全周期（亮/灭各 300 ms） */

volatile uint32_t g_integ_inited;
volatile uint32_t g_integ_attempts;
volatile uint32_t g_integ_ok;
volatile uint32_t g_integ_deny;
volatile uint32_t g_integ_ev_err;
volatile uint32_t g_integ_ev_persist_err;

static keypad_matrix_t  s_mat;
static keypad_events_t  s_mev;
static key_input_t      s_ki;
static lock_auth_t      s_auth;
static rfid_card_t      s_card;
static rgb_indicator_t  s_rgb;
static hall_sensor_t    s_hall;
static beep_timer_t     s_beep;
static uint16_t         s_last_fp_page;  /* 最近一次指纹命中页号（FP_AUTH_PAGE_NONE=无） */

/* ---- 02/03/04/05 集成实例（全部串行在 Input 任务上下文调用）---- */
static lock_access_t       s_access;
static lock_pin_policy_t   s_pin;
static lock_pin_bridge_t   s_bridge;
static lock_alert_port_t   s_alert;
static lock_event_window_t s_evwin;
static int (*s_log_load)(lock_event_window_t *);
static int (*s_log_append)(const lock_event_t *);
void lock_integ_set_event_log(int (*load)(lock_event_window_t *),
                              int (*append)(const lock_event_t *))
{
    s_log_load = load;
    s_log_append = append;
}
static uint64_t            s_door_long_active_id;  /* 当前门久开 active 事件号（recovered 引用；0=无） */

static uint32_t            s_last_person;         /* 最近认证归属人员（0=未绑定） */
static const lock_access_store_t *s_access_store; /* 可选注入（SIM/未来板端）；NULL=纯内存演示 */
static uint8_t s_event_base_set;
static uint8_t             s_access_ok;           /* 02 init==OK（失败=空且 fail-closed） */
static uint8_t             s_pin_load_err;        /* 03 策略恢复失败（含 02 装载失败）→ PIN 拒绝 */
static uint8_t             s_random_bound;        /* 1=已显式绑定随机源（否则拒绝签发临时码） */
static lock_pin_random_if_t s_random;
static lock_pin_clock_t    s_clock;               /* 可信 Unix 秒（0/未对时 trusted=0） */
static lock_alert_dnd_t    s_dnd_mode = LOCK_ALERT_DND_AUTO;
static uint8_t             s_local_time_known;
static uint8_t             s_local_hour;
static uint8_t             s_local_minute;

/* ---- v0.3.x/L2 管理会话守卫与异步管理操作状态（全部在 Input 任务上下文串行）---- */
static lock_integ_admin_guard_fn s_admin_guard;
static void             *s_admin_guard_ctx;
static uint32_t          s_last_now;
static uint8_t           s_mgmt_active;
static uint8_t           s_mgmt_op;
static uint8_t           s_mgmt_stage;
static int               s_mgmt_last_rc;
static uint32_t          s_mgmt_user;
static uint32_t          s_mgmt_deadline;
static uint16_t          s_mgmt_page;
static uint16_t          s_mgmt_last_page;
static uint8_t           s_mgmt_last_uid[10]; /* 最近一次录卡成功捕获的真实 UID（CARDADD 终态回传） */
static uint8_t           s_mgmt_last_uid_len;
static uint8_t           s_mgmt_fp_bits[125]; /* 02 已占用指纹页位图（1000 bit） */

/* 静态策略工作区与 03 lock_pin_bridge_t 自带工作区（w_acc/w_pin）共用 .bss 口径：
 * 01 不再另外声明快照副本，load/sync 均走 bridge（整改后其栈仅指针级）。 */

/* 挂起普通反馈：本拍输入事件先入队，04 tick 后按 normal_allowed / dnd_silenced 发放。 */
static uint8_t                   s_pend_beep;
static uint32_t                  s_pend_beep_ms;
static uint8_t                   s_pend_tts_on;
static uint8_t                   s_pend_tts_id;
static lock_alert_beep_owner_t   s_prev_owner;

/* ---------------- 串口脱敏报告（不引入 stdio） ---------------- */

static size_t ap_str(char *b, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        if ((pos + 1u) < cap) { b[pos] = *s; }
        pos++;
        s++;
    }
    return pos;
}

static size_t ap_u32(char *b, size_t cap, size_t pos, uint32_t v)
{
    char d[10];
    size_t n = 0u;

    if (v == 0u) { d[n++] = '0'; }
    else { while (v > 0u) { d[n++] = (char)('0' + (v % 10u)); v /= 10u; } }
    while (n > 0u) { n--; if ((pos + 1u) < cap) { b[pos] = d[n]; } pos++; }
    return pos;
}

static char   s_line[96];

static void integ_send_line(size_t pos)
{
    if (pos >= sizeof(s_line)) { pos = sizeof(s_line) - 1u; }
    s_line[pos] = '\0';
    if (pos > 0u)
    {
        (void)bsp_uart1_send_heartbeat((const uint8_t *)s_line, (uint32_t)pos);
    }
}

static void integ_report_attempt(char mch, int ok)
{
    size_t p = 0u;

    p = ap_str(s_line, sizeof(s_line), p, "IA m=");
    if ((p + 1u) < sizeof(s_line)) { s_line[p] = mch; }
    p++;
    p = ap_str(s_line, sizeof(s_line), p, ok != 0 ? " ok=1" : " ok=0");
    p = ap_str(s_line, sizeof(s_line), p, " fail=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_auth_fail_count(&s_auth));
    p = ap_str(s_line, sizeof(s_line), p, " st=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_auth_state(&s_auth));
    p = ap_str(s_line, sizeof(s_line), p, "\r\n");
    integ_send_line(p);
}

/* 持久化/存储失败脱敏行（不写任何凭据；供现场回归核对 fail-closed 是否触发）。 */
static void integ_report_store_error(char mch)
{
    size_t p = 0u;

    p = ap_str(s_line, sizeof(s_line), p, "SE m=");
    if ((p + 1u) < sizeof(s_line)) { s_line[p] = mch; }
    p++;
    p = ap_str(s_line, sizeof(s_line), p, " store=1\r\n");
    integ_send_line(p);
}

/* 管理操作脱敏结果行：只含操作号与返回码，不含 PIN/卡号/页号明文。 */
static size_t ap_i32(char *b, size_t cap, size_t pos, int32_t v)
{
    uint32_t u;

    if (v < 0)
    {
        if ((pos + 1u) < cap) { b[pos] = '-'; }
        pos++;
        u = (uint32_t)(-(v + 1)) + 1u;
    }
    else
    {
        u = (uint32_t)v;
    }
    return ap_u32(b, cap, pos, u);
}

static void integ_report_mgmt(uint8_t op, int rc)
{
    size_t p = 0u;

    p = ap_str(s_line, sizeof(s_line), p, "MG op=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)op);
    p = ap_str(s_line, sizeof(s_line), p, " rc=");
    p = ap_i32(s_line, sizeof(s_line), p, (int32_t)rc);
    p = ap_str(s_line, sizeof(s_line), p, "\r\n");
    integ_send_line(p);
}

static void integ_report_cfg(void)
{
    size_t p = 0u;

    p = ap_str(s_line, sizeof(s_line), p, "CFG acc_ok=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)s_access_ok);
    p = ap_str(s_line, sizeof(s_line), p, " pin_err=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)s_pin_load_err);
    p = ap_str(s_line, sizeof(s_line), p, " store=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_integ_store_ready());
    p = ap_str(s_line, sizeof(s_line), p, " rand=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)s_random_bound);
    p = ap_str(s_line, sizeof(s_line), p, " card=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_access_card_count(&s_access));
    p = ap_str(s_line, sizeof(s_line), p, " fp=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_access_fp_count(&s_access));
    p = ap_str(s_line, sizeof(s_line), p, " temp=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_pin_policy_count(&s_pin));
    p = ap_str(s_line, sizeof(s_line), p, "\r\n");
    integ_send_line(p);
}

static void integ_report_status(void)
{
    size_t p = 0u;

    p = ap_str(s_line, sizeof(s_line), p, "IS st=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_auth_state(&s_auth));
    p = ap_str(s_line, sizeof(s_line), p, " fail=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_auth_fail_count(&s_auth));
    p = ap_str(s_line, sizeof(s_line), p, " ok=");
    p = ap_u32(s_line, sizeof(s_line), p, g_integ_ok);
    p = ap_str(s_line, sizeof(s_line), p, " deny=");
    p = ap_u32(s_line, sizeof(s_line), p, g_integ_deny);
    p = ap_str(s_line, sizeof(s_line), p, " cap=");
    p = ap_u32(s_line, sizeof(s_line), p, g_fp_auth_capacity);
    p = ap_str(s_line, sizeof(s_line), p, "\r\n");
    integ_send_line(p);
}

static void integ_record_door_long(uint16_t events, uint32_t now_ms);
static void integ_queue_tts(uint8_t id);

/* 04 告警事件出口：输出脱敏标签行；并把门久开 active/recovered 写入 05 事件窗口，
 * 以复用事件号与断网回放（docs/04 §4.2 ALERT）。锁定报警仍由 STATE 派生，不写窗口。 */
static void integ_alert_sink(void *ctx, uint16_t events, uint32_t now_ms)
{
    size_t p = 0u;
    int n;

    (void)ctx;
    p = ap_str(s_line, sizeof(s_line), p, "AL ev=");
    if ((p + 1u) < sizeof(s_line))
    {
        n = lock_alert_port_events_label(events, &s_line[p], sizeof(s_line) - p);
        if (n > 0) { p += (size_t)n; }
    }
    p = ap_str(s_line, sizeof(s_line), p, "\r\n");
    integ_send_line(p);

    /* 门久开首次触发（active 记录边沿）：语音提示“门未关，请关门”；其后每 30s 提醒不重复播报。 */
    if ((events & (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECORD) != 0u)
    {
        integ_queue_tts((uint8_t)TTS_ID_DOOR_AJAR);
    }
    integ_record_door_long(events, now_ms);
}

/* 05 事件写失败脱敏报告：只带方法字母，不含卡号/凭据输入值。 */
static void integ_report_event_write_err(char mch)
{
    size_t p = 0u;

    p = ap_str(s_line, sizeof(s_line), p, "EVW m=");
    if ((p + 1u) < sizeof(s_line)) { s_line[p] = mch; }
    p++;
    p = ap_str(s_line, sizeof(s_line), p, " err=1\r\n");
    integ_send_line(p);
}

/*
 * 统一写 05 事件窗口并核查返回值（0 = 写入失败，事件号未推进）：
 * - 仅「刷卡且真实开锁成功」（result==OK 且 method==CARD）调 lock_event_window_record_uid，
 *   传原始 UID 字节与实际长度（4/7/10，保留前导零与字节序，不做整数截断）；
 * - 其余（含刷卡拒绝/锁定/通知失败）走 lock_event_window_record，且 R 的 cred_ref 强制 0，
 *   事件窗口内部也不保存真实卡号（uid 为全零占位），TCP DENY 由适配层省略 uid；
 * - 写失败异常处理：unlock 通知已入队成功时不回滚 s_auth（避免门已动作而状态倒退），
 *   改为累加 g_integ_ev_err 并输出脱敏行 `EVW m=<m> err=1`，不静默吞掉丢事件。
 */
static void integ_persist_event_high_water(void);

static uint64_t integ_record_event(uint8_t ev_method, char mch, uint32_t now,
                                   uint32_t person, uint32_t cred_ref,
                                   uint8_t result, const uint8_t *uid,
                                   uint8_t uid_len)
{
    uint64_t ev_id;
    uint64_t occurred_ms = 0u;
    uint8_t time_trusted = 0u;

    (void)now; /* 发生时间只取可信 UTC 时钟；单调毫秒不是 UTC，不写入未知事件 */

    if ((s_clock.trusted != 0u) && (s_clock.unix_sec != 0u))
    {
        occurred_ms = (uint64_t)s_clock.unix_sec * 1000u;
        time_trusted = 1u;
    }

    if ((ev_method == (uint8_t)LOCK_EVENT_METHOD_CARD) &&
        (result == (uint8_t)LOCK_EVENT_RESULT_OK))
    {
        ev_id = lock_event_window_record_uid(&s_evwin, occurred_ms, ev_method,
            person, uid, uid_len, result, time_trusted);
    }
    else
    {
        uint32_t ref = (ev_method == (uint8_t)LOCK_EVENT_METHOD_CARD) ? 0u : cred_ref;

        ev_id = lock_event_window_record(&s_evwin, occurred_ms, ev_method, person, ref,
            result, time_trusted);
    }

    if (ev_id == 0u)
    {
        g_integ_ev_err++;
        integ_report_event_write_err(mch);
        return ev_id;
    }

    integ_persist_event_high_water();
    return ev_id;
}

/* 门久开告警事件写入 05 事件窗口并持久化高水位（docs/04 §4.2 ALERT）。
 * 同拍可同时有 record 与 recover 两个标志，分别处理；失败只计数与脱敏行，不阻塞认证。 */
static void integ_persist_event_high_water(void)
{
    lock_event_window_state_t st;
    uint64_t old_last;
    uint64_t old_ev;

    if (lock_integ_store_ready() == 0) { return; }
    lock_event_window_export_state(&s_evwin, &st);
    lock_access_event_high_water_get(&s_access, &old_last, &old_ev);
    if (lock_access_event_high_water_set(&s_access, st.last_id, st.evicted_through) != LOCK_ACCESS_OK)
    {
        g_integ_ev_persist_err++;
        return;
    }
    /* Verified entries carry their own sequence. Do not erase the
     * credential sector for each punch. On error save at least the ID. */
    if (s_log_append != NULL && s_evwin.count != 0u)
    {
        uint32_t pos = (s_evwin.first + s_evwin.count - 1u) % LOCK_EVENT_WINDOW_CAPACITY;
        if (s_log_append(&s_evwin.entries[pos]) == 0) { return; }
        g_integ_ev_persist_err++;
    }
    if (lock_access_flush(&s_access) != LOCK_ACCESS_OK)
    {
        (void)lock_access_event_high_water_set(&s_access, old_last, old_ev);
        g_integ_ev_persist_err++;
    }
}

static void integ_record_door_long(uint16_t events, uint32_t now_ms)
{
    uint64_t occurred_ms = 0u;
    uint8_t time_trusted = 0u;
    uint64_t id;

    (void)now_ms; /* 发生时间只取可信 UTC 时钟；单调毫秒不是 UTC */
    if ((s_clock.trusted != 0u) && (s_clock.unix_sec != 0u))
    {
        occurred_ms = (uint64_t)s_clock.unix_sec * 1000u;
        time_trusted = 1u;
    }
    if ((events & (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECORD) != 0u)
    {
        id = lock_event_window_record_alert(&s_evwin, occurred_ms, 0u, 0u, time_trusted);
        if (id == 0u) { g_integ_ev_err++; integ_report_event_write_err('L'); }
        else { s_door_long_active_id = id; integ_persist_event_high_water(); }
    }
    if ((events & (uint16_t)LOCK_ALERT_EV_DOOR_LONG_RECOVER) != 0u)
    {
        id = lock_event_window_record_alert(&s_evwin, occurred_ms, 1u,
                                            s_door_long_active_id, time_trusted);
        if (id == 0u) { g_integ_ev_err++; integ_report_event_write_err('R'); }
        else { s_door_long_active_id = 0u; integ_persist_event_high_water(); }
    }
}

/* ---------------- 声光反馈 ---------------- */

static void integ_beep(uint32_t now, uint32_t ms)
{
    bsp_beep_set(1);
    beep_timer_start(&s_beep, now, ms);
}

static void integ_tts(uint8_t id)
{
    const tts_catalog_entry_t *e;

    /* 主动口播按需查目录；不在本行打印编号/内容（仅脱敏提示）。 */
    e = tts_catalog_lookup(id);
    if (e != NULL)
    {
        (void)bsp_usart6_tx_send(e->payload, (uint32_t)e->len);
    }
}

static void integ_queue_beep(uint32_t ms)
{
    if (s_pend_beep == 0u)
    {
        s_pend_beep = 1u;
        s_pend_beep_ms = ms;
    }
}

static void integ_queue_tts(uint8_t id)
{
    /* 原有反馈优先；本拍的最终结果替换尚未发送的录入引导。 */
    if ((s_pend_tts_on == 0u) || (s_pend_tts_id == TTS_ID_CARD_WAIT) ||
        (s_pend_tts_id == TTS_ID_FP_REPEAT) ||
        ((s_pend_tts_id >= TTS_ID_CARD_WAIT) && (id < TTS_ID_CARD_WAIT)))
    {
        s_pend_tts_on = 1u;
        s_pend_tts_id = id;
    }
}

/* ---------------- 认证裁决与反馈 ---------------- */

/* 一次已交 lock_auth 的认证结果（成功/失败计数语义保持基线）。 */
static void integ_attempt(lock_auth_method_t m, char mch, uint8_t ev_method,
                          int credential_ok, uint32_t now, uint32_t person,
                          uint32_t cred_ref, const uint8_t *uid, uint8_t uid_len)
{
    lock_auth_t auth_before;
    int fired;
    int notified = 0;

    auth_before = s_auth; /* 通知失败时的状态回滚快照（仅回滚 lock_auth，不回滚已核销凭据权限） */
    g_integ_attempts++;
    fired = lock_auth_attempt(&s_auth, m, credential_ok, now);

    if (fired != 0)
    {
        /* 触发一次开锁裁决：先通知 Lock 任务（非阻塞入队），确认入队成功才算放行成功。 */
        notified = (rtos_app_notify_unlock((uint32_t)m) != 0) ? 1 : 0;
        if (notified != 0)
        {
            g_integ_ok++;
            integ_queue_beep(200u);
            integ_queue_tts((uint8_t)TTS_ID_UNLOCKED);
        }
        else
        {
            /* 内部通知失败（Lock 任务未收到开锁事件，实际未开门）：
             * - 成功计数 g_integ_ok 不增；s_auth 整体回滚到尝试前：撤销 UNLOCKED 态、虚假 5 s
             *   deadline 与内部 unlock_count 虚增，同时保持原 fail_count（不计入用户密码错误，
             *   也不改变既有失败计数、不触发 LOCKOUT），RGB 随状态回到非绿待机/原拒绝显示；
             * - 不播 TTS_UNLOCKED / 200 ms 成功蜂鸣，也不播密码错误语音（避免误导为用户输错）；
             * - 05 事件窗口按未放行记 DENY（下方统一分支），g_integ_deny 同步计一次未放行，
             *   IA 行报 ok=0；
             * - 临时码（mch='T'）在 03 桥裁决时已核销并落盘：此处明确保持已消费状态，绝不回补
             *   余量或恢复已删记录（未经确认不恢复已消费权限）；如需再次开门须重新提交有效
             *   凭据或由管理端重新签发。 */
            s_auth = auth_before;
            g_integ_deny++;
        }
    }
    else if (credential_ok != 0)
    {
        /* 解锁窗口内重复正确凭据（或锁定期正确凭据静默分支）：不续期、不重复反馈。 */
    }
    else if (lock_auth_is_locked_out(&s_auth) != 0)
    {
        g_integ_deny++;
        /* 锁定声光由 04 报警节奏负责（红灯+三次蜂鸣），这里只提示语音，不另起蜂鸣。 */
        integ_queue_tts((uint8_t)TTS_ID_LOCKED);
    }
    else
    {
        g_integ_deny++;
        integ_queue_beep(400u);
        integ_queue_tts((uint8_t)TTS_ID_DENIED);
    }

    /* 05 事件：仅真实触发开锁裁决且通知 Lock 任务成功入队才记一次 UNLOCK（OK）；
     * 刷卡 OK 才由 integ_record_event 走 record_uid 写入完整原始 UID；
     * 窗口内重复正确凭据按不续期忽略（不写事件）；锁定期正确凭据、凭据错误、
     * 以及触发但通知入队失败均未成功开锁，按 docs/04 记 DENY 且不携带真实卡号。 */
    if (fired != 0 && notified != 0)
    {
        (void)integ_record_event(ev_method, mch, now, person, cred_ref,
            (uint8_t)LOCK_EVENT_RESULT_OK, uid, uid_len);
    }
    else if ((fired != 0) || (lock_auth_is_locked_out(&s_auth) != 0) || (credential_ok == 0))
    {
        (void)integ_record_event(ev_method, mch, now, person, cred_ref,
            (uint8_t)LOCK_EVENT_RESULT_DENY, NULL, 0u);
    }
    /* 通知失败时实际未放行，IA 报 ok=0（不沿用 credential_ok 造成“未开门却 ok=1”）。 */
    integ_report_attempt(mch, (fired != 0 && notified == 0) ? 0 : credential_ok);
}

/* fail-closed：凭据无法被权威模块确认（存储失败/策略不可用/无持久化下的临时码）。
 * 不计 lock_auth 密码失败次数（避免因内部存储故障把合法用户锁死），但不放行、记 DENY 事件。 */
static void integ_reject_noauth(char mch, uint8_t ev_method, uint32_t now, uint32_t person,
                                int report_se)
{
    g_integ_attempts++;
    g_integ_deny++;
    integ_queue_beep(400u);
    integ_queue_tts((uint8_t)TTS_ID_DENIED);
    if (report_se != 0)
    {
        integ_report_store_error(mch);
    }
    (void)integ_record_event(ev_method, mch, now, person, 0u,
        (uint8_t)LOCK_EVENT_RESULT_DENY, NULL, 0u);
    integ_report_attempt(mch, 0);
}

/* 03 返回 IGNORED_*（锁定中/开锁窗口内）：不匹配、不续期、不调用 lock_auth_attempt、不计失败。
 * 事件区分：锁定拒绝记 DENY；解锁窗口内忽略不写事件（避免把忽略当拒绝或成功）。 */
static void integ_ignored(char mch, uint8_t ev_method, uint32_t now, int locked)
{
    g_integ_attempts++;
    if (locked != 0)
    {
        g_integ_deny++;
        integ_queue_tts((uint8_t)TTS_ID_LOCKED);
        (void)integ_record_event(ev_method, mch, now, 0u, 0u,
            (uint8_t)LOCK_EVENT_RESULT_DENY, NULL, 0u);
    }
    integ_report_attempt(mch, 0);
}

/* 从 02 普通 PIN 摘要构造 03 verifier（与 lock_pin_bridge 的 br_normal_verifier 字段一致）。
 * 输出普通码真实长度（6..12）；未设置或长度非法返回 0（不匹配任何码）。 */
static int integ_normal_verifier(lock_pin_verifier_t *out, uint8_t *out_len)
{
    if (out_len != NULL) { *out_len = 0u; }
    if (out == NULL) { return 0; }
    memset(out, 0, sizeof(*out));
    if ((s_access_ok == 0u) || (s_access.pin_set == 0u)) { return 0; }
    if ((s_access.pin_len < (uint8_t)LOCK_PIN_MIN_LEN) ||
        (s_access.pin_len > (uint8_t)LOCK_PIN_MAX_LEN)) { return 0; }
    memcpy(out->bytes, s_access.pin_salt, LOCK_ACCESS_PIN_SALT_LEN);
    memcpy(&out->bytes[LOCK_ACCESS_PIN_SALT_LEN], s_access.pin_digest,
           LOCK_ACCESS_PIN_DIGEST_LEN);
    if (out_len != NULL) { *out_len = s_access.pin_len; }
    return 1;
}

/* v0.6.0：认证归属人员状态检查（0=未绑定允许；非零须存在且启用）。
 * 停用/已删除/查无此人一律视为不可授权，绝不回退成未绑定。 */
static int integ_person_ok(uint32_t person)
{
    if (person == 0u) { return 1; }
    if (s_access_ok == 0u) { return 0; }
    return (lock_access_user_exists(&s_access, person) != 0) ? 1 : 0;
}

/* ---------------- v0.3.x/L2 管理入口实现 ---------------- */

static int integ_admin_authorized(uint32_t session_id, uint8_t op)
{
    if (s_admin_guard == NULL)
    {
        return 0; /* 整机默认无已认证会话入口：全部管理操作拒绝 */
    }
    return (s_admin_guard(s_admin_guard_ctx, session_id, op) != 0) ? 1 : 0;
}

/* 落盘失败后从旧快照回滚内存（02 重载 + 03 策略重新导入），避免内存与介质不一致。 */
static void integ_rollback_from_store(void)
{
    lock_access_rc_t rc = lock_access_load(&s_access);

    if (rc != LOCK_ACCESS_OK)
    {
        s_access_ok = 0u;
        s_pin_load_err = 1u; /* 回滚也失败：保持失败关闭，不启用半截凭据 */
        return;
    }
    s_access_ok = 1u;
    s_pin_load_err = (lock_pin_bridge_load(&s_bridge) == 0) ? 0u : 1u;
}

static void integ_mgmt_finish(int rc)
{
    uint8_t op = s_mgmt_op;

    if ((op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL) ||
        (op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE))
    {
        s_mgmt_last_page = s_mgmt_page;
    }
    s_mgmt_active = 0u;
    s_mgmt_stage = 0u;
    s_mgmt_last_rc = rc;
    if ((op == LOCK_INTEG_ADMIN_OP_CARD_ENROLL) || (op == LOCK_INTEG_ADMIN_OP_FP_ENROLL))
    {
        if (rc == LOCK_ACCESS_OK) { integ_queue_tts(TTS_ID_SAVED); }
        else if (rc == LOCK_INTEG_ADMIN_ERR_CANCELLED) { integ_queue_tts(TTS_ID_CANCEL); }
        else if (rc == LOCK_INTEG_ADMIN_ERR_TIMEOUT) { integ_queue_tts(TTS_ID_TIMEOUT); }
        else { integ_queue_tts(TTS_ID_FAILED); }
    }
    integ_report_mgmt(op, rc);
}

static int integ_admin_ready(void)
{
    if (s_access_ok == 0u) { return (int)LOCK_ACCESS_ERR_STATE; }
    if (lock_integ_store_ready() == 0) { return (int)LOCK_ACCESS_ERR_STORE; }
    if (s_mgmt_active != 0u) { return (int)LOCK_INTEG_ADMIN_ERR_BUSY; }
    return 0;
}

static uint32_t integ_admin_timeout(uint32_t timeout_ms)
{
    if (timeout_ms == 0u) { return 30000u; }
    if (timeout_ms > 60000u) { return 60000u; }
    return timeout_ms;
}

void lock_integ_bind_admin_guard(lock_integ_admin_guard_fn fn, void *ctx)
{
    /* 先写 ctx 再发布函数指针：Input 任务看到非 NULL 守卫时 ctx 已是新值。 */
    s_admin_guard_ctx = (fn != NULL) ? ctx : NULL;
    s_admin_guard = fn;
}

void lock_integ_admin_status(lock_integ_admin_status_t *out)
{
    if (out == NULL) { return; }
    out->active = s_mgmt_active;
    out->op = s_mgmt_op;
    out->stage = (s_mgmt_active != 0u) ? s_mgmt_stage : 0u;
    out->last_rc = s_mgmt_last_rc;
    out->last_page = s_mgmt_last_page;
    out->last_uid_len = s_mgmt_last_uid_len;
    if (s_mgmt_last_uid_len > 0u)
    {
        memcpy(out->last_uid, s_mgmt_last_uid, s_mgmt_last_uid_len);
    }
}

int lock_integ_admin_pin_set(uint32_t session_id, const char *pin_text, uint32_t user_id)
{
    uint8_t digits[LOCK_PIN_MAX_LEN];
    size_t len;
    uint16_t i;
    lock_access_rc_t rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_PIN_SET) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if (user_id != 0u) { return (int)LOCK_ACCESS_ERR_CONFLICT; }
    if (pin_text == NULL)
    {
        return (int)LOCK_ACCESS_ERR_ARG;
    }
    len = strlen(pin_text);
    if ((len < (size_t)LOCK_PIN_MIN_LEN) || (len > (size_t)LOCK_PIN_MAX_LEN))
    {
        return (int)LOCK_ACCESS_ERR_ARG;
    }
    memset(digits, 0, sizeof(digits));
    for (i = 0u; i < (uint16_t)len; i++)
    {
        if ((pin_text[i] < '0') || (pin_text[i] > '9'))
        {
            memset(digits, 0, sizeof(digits));
            return (int)LOCK_ACCESS_ERR_ARG;
        }
        digits[i] = (uint8_t)(pin_text[i] - '0');
    }
    ready = integ_admin_ready();
    if ((ready == 0) && (s_pin_load_err != 0u))
    {
        ready = (int)LOCK_ACCESS_ERR_STATE; /* 03 策略装载失败：无法判定冲突，保守拒绝 */
    }
    if (ready != 0)
    {
        memset(digits, 0, sizeof(digits));
        return ready;
    }

    /* 改普通码前反向冲突检查（docs/42 §2）：与同长有效临时码同值、或仍保存更长有效临时码
     * （仅凭校验值不能排除包含完整新普通码）→ 保守拒绝；不自动删除临时码、不泄露凭据。 */
    if (lock_pin_bridge_normal_conflict(&s_bridge, digits, (uint8_t)len) != 0)
    {
        memset(digits, 0, sizeof(digits));
        integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_PIN_SET, (int)LOCK_ACCESS_ERR_CONFLICT);
        return (int)LOCK_ACCESS_ERR_CONFLICT;
    }

    lock_access_admin_set_online(&s_access, 1);
    /* 历史绑定必须换不同新码，不能通过重设原值把个人凭据变为共享。 */
    if ((lock_access_pin_bound_user(&s_access) != 0u) &&
        (lock_access_pin_verify(&s_access, digits, (uint8_t)len, NULL) != 0))
    {
        rc = LOCK_ACCESS_ERR_CONFLICT;
    }
    else { rc = lock_access_pin_set(&s_access, digits, (uint8_t)len, 0u); }
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK)
        {
            /* 写盘失败：从旧快照重载回滚（与其它管理操作统一语义）；
             * 旧快照不可用时 s_access_ok=0 失败关闭，不恢复默认授权、不报成功。 */
            integ_rollback_from_store();
        }
    }
    lock_access_admin_set_online(&s_access, 0);
    memset(digits, 0, sizeof(digits));
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_PIN_SET, (int)rc);
    return (int)rc;
}

int lock_integ_admin_cred_store(uint32_t session_id,
    const uint8_t *salt, uint8_t salt_len,
    const uint8_t *hash, uint8_t hash_len, uint32_t iterations)
{
    lock_access_rc_t rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_PASSWORD_SET) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }

    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_admin_cred_set(&s_access, salt, salt_len, hash, hash_len, iterations);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK)
        {
            integ_rollback_from_store(); /* 写盘失败：从旧快照恢复，旧口令继续有效 */
        }
    }
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_PASSWORD_SET, (int)rc);
    return (int)rc;
}

/* ---- v0.6.0 人员管理（op16..25，docs/04 §3.1）---- */

static void integ_copy_name(char *dst, uint32_t cap, const char *src)
{
    uint32_t i = 0u;

    if ((dst == NULL) || (cap == 0u)) { return; }
    while (((i + 1u) < cap) && (src != NULL) && (src[i] != '\0'))
    {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

int lock_integ_admin_user_add(uint32_t session_id, uint32_t user_id, const char *name)
{
    lock_access_rc_t rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_USER_ADD) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if ((name == NULL) || (user_id == 0u)) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_user_add_with_id(&s_access, user_id, name);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK) { integ_rollback_from_store(); }
    }
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_USER_ADD, (int)rc);
    return (int)rc;
}

int lock_integ_admin_user_count(uint32_t session_id, uint16_t *count)
{
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_USER_LIST) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if (count == NULL) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    *count = lock_access_user_count(&s_access);
    return (int)LOCK_ACCESS_OK;
}

int lock_integ_admin_user_get(uint32_t session_id, uint32_t user_id,
                              char *name_out, uint32_t cap)
{
    const lock_access_person_t *per;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_USER_GET) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if ((name_out == NULL) || (cap == 0u) || (user_id == 0u))
    {
        return (int)LOCK_ACCESS_ERR_ARG;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    per = lock_access_user_find(&s_access, user_id);
    if ((per == NULL) || (per->status == (uint8_t)LOCK_ACCESS_PERSON_DELETED))
    {
        return (int)LOCK_ACCESS_ERR_NOTFOUND;
    }
    integ_copy_name(name_out, cap, per->name);
    return (int)LOCK_ACCESS_OK;
}

int lock_integ_admin_user_next(uint32_t session_id, uint32_t after_user_id,
                               uint32_t *out_user_id, char *name_out, uint32_t cap,
                               int *out_enabled)
{
    uint16_t i;
    uint32_t best_id = 0u;
    const lock_access_person_t *best = NULL;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_USER_NEXT) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if ((out_user_id == NULL) || (name_out == NULL) || (cap == 0u) || (out_enabled == NULL))
    {
        return (int)LOCK_ACCESS_ERR_ARG;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    *out_user_id = 0u;
    *out_enabled = 0;
    name_out[0] = '\0';
    /* 按 user_id 数值找严格大于游标的最小现存编号，不依赖槽位顺序或编号连续。 */
    for (i = 0u; i < s_access.person_count; i++)
    {
        const lock_access_person_t *per = &s_access.persons[i];
        if (per->status == (uint8_t)LOCK_ACCESS_PERSON_DELETED) { continue; }
        if (per->user_id <= after_user_id) { continue; }
        if ((best == NULL) || (per->user_id < best_id))
        {
            best = per;
            best_id = per->user_id;
        }
    }
    if (best == NULL) { return (int)LOCK_ACCESS_OK; } /* 末尾：found=0 */
    *out_user_id = best->user_id;
    *out_enabled = (best->status == (uint8_t)LOCK_ACCESS_PERSON_ACTIVE) ? 1 : 0;
    integ_copy_name(name_out, cap, best->name);
    return (int)LOCK_ACCESS_OK;
}

int lock_integ_admin_user_rename(uint32_t session_id, uint32_t user_id, const char *name)
{
    lock_access_rc_t rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_USER_RENAME) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if ((name == NULL) || (user_id == 0u)) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_user_rename(&s_access, user_id, name);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK) { integ_rollback_from_store(); }
    }
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_USER_RENAME, (int)rc);
    return (int)rc;
}

int lock_integ_admin_user_set_enabled(uint32_t session_id, uint32_t user_id, int enabled)
{
    lock_access_rc_t rc = LOCK_ACCESS_OK;
    const lock_access_person_t *per;
    uint8_t want;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_USER_SET_ENABLED) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if (user_id == 0u) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    want = (uint8_t)((enabled != 0) ? LOCK_ACCESS_PERSON_ACTIVE : LOCK_ACCESS_PERSON_DISABLED);
    per = lock_access_user_find(&s_access, user_id);
    if ((per == NULL) || (per->status == (uint8_t)LOCK_ACCESS_PERSON_DELETED) ||
        (per->status > (uint8_t)LOCK_ACCESS_PERSON_DISABLED))
    {
        return (int)LOCK_ACCESS_ERR_NOTFOUND;
    }
    /* 设置同值成功且不重复写盘。 */
    if (per->status == want) { return (int)LOCK_ACCESS_OK; }
    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_user_set_enabled(&s_access, user_id, enabled);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK) { integ_rollback_from_store(); }
    }
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_USER_SET_ENABLED, (int)rc);
    return (int)rc;
}

int lock_integ_admin_user_delete(uint32_t session_id, uint32_t user_id)
{
    lock_access_rc_t rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_USER_DEL) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if (user_id == 0u) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    if ((user_id != 0u) && (lock_access_pin_bound_user(&s_access) == user_id))
    {
        return (int)LOCK_ACCESS_ERR_CONFLICT; /* 先轮换历史绑定密码 */
    }
    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_user_delete(&s_access, user_id);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK) { integ_rollback_from_store(); }
    }
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_USER_DEL, (int)rc);
    return (int)rc;
}

int lock_integ_admin_card_bind(uint32_t session_id, const uint8_t *uid, uint8_t uid_len,
                               uint32_t user_id)
{
    lock_access_rc_t rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_CARDBIND) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if ((uid == NULL) || ((uid_len != 4u) && (uid_len != 7u) && (uid_len != 10u)))
    {
        return (int)LOCK_ACCESS_ERR_ARG;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_card_bind(&s_access, uid, uid_len, user_id);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK) { integ_rollback_from_store(); }
    }
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_CARDBIND, (int)rc);
    return (int)rc;
}

int lock_integ_admin_fp_bind(uint32_t session_id, uint16_t page, uint32_t user_id)
{
    lock_access_rc_t rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_FPBIND) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if (page > 999u) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_fp_bind(&s_access, page, user_id);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK) { integ_rollback_from_store(); }
    }
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_FPBIND, (int)rc);
    return (int)rc;
}

int lock_integ_admin_pin_bind(uint32_t session_id, uint32_t user_id)
{
    (void)user_id;
    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_PINBIND) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    return (int)LOCK_ACCESS_ERR_CONFLICT;
}

int lock_integ_admin_user_unbind(uint32_t session_id, uint32_t user_id)
{
    lock_access_rc_t rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_USER_UNBIND) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if (user_id == 0u) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    {
        const lock_access_person_t *per = lock_access_user_find(&s_access, user_id);
        if ((per == NULL) || (per->status == (uint8_t)LOCK_ACCESS_PERSON_DELETED))
        {
            return (int)LOCK_ACCESS_ERR_NOTFOUND;
        }
        if (per->status != (uint8_t)LOCK_ACCESS_PERSON_ACTIVE)
        {
            return (int)LOCK_ACCESS_ERR_CONFLICT; /* 停用人员禁止旧接口解绑/删除 */
        }
    }

    if ((user_id != 0u) && (lock_access_pin_bound_user(&s_access) == user_id))
    {
        return (int)LOCK_ACCESS_ERR_CONFLICT; /* 先轮换历史绑定密码 */
    }
    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_user_delete(&s_access, user_id); /* 仅解绑：卡/指纹/PIN 本体保留 */
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK)
        {
            integ_rollback_from_store(); /* 从旧快照恢复人员与归属 */
        }
    }
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_USER_UNBIND, (int)rc);
    return (int)rc;
}

int lock_integ_admin_card_revoke(uint32_t session_id, const uint8_t *uid, uint8_t uid_len)
{
    int rc;
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_REVOKE) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if ((uid == NULL) || ((uid_len != 4u) && (uid_len != 7u) && (uid_len != 10u)))
    {
        return (int)LOCK_ACCESS_ERR_ARG;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }

    rc = lock_integ_card_remove_uid(uid, uid_len); /* 删除卡本体（撤销权限）+ 落盘/回滚 */
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_CARD_REVOKE, rc);
    return rc;
}

int lock_integ_admin_remote_unlock(uint32_t session_id)
{
    uint32_t before_ok;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    /* 仅待机且无异步管理操作时受理；开锁窗口/拒绝/锁定或录入进行中均拒绝（BUSY）。 */
    if ((s_mgmt_active != 0u) || (lock_auth_state(&s_auth) != LOCK_AUTH_STATE_IDLE))
    {
        return (int)LOCK_INTEG_ADMIN_ERR_BUSY;
    }
    before_ok = g_integ_ok;
    integ_attempt(LOCK_AUTH_METHOD_PIN, 'U', LOCK_EVENT_METHOD_REMOTE, 1,
                  s_last_now, 0u, 0u, NULL, 0u);
    /* 真实开锁裁决成功并已通知 Lock 任务才算受理成功；否则返回 BUSY，不伪造成功。 */
    if (g_integ_ok == before_ok)
    {
        return (int)LOCK_INTEG_ADMIN_ERR_BUSY;
    }
    return 0;
}

int lock_integ_admin_card_enroll_begin(uint32_t session_id, uint32_t user_id, uint32_t timeout_ms)
{
    int ready;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    if (user_id != 0u)
    {
        const lock_access_person_t *per = lock_access_user_find(&s_access, user_id);
        if ((per == NULL) || (per->status == (uint8_t)LOCK_ACCESS_PERSON_DELETED))
        {
            return (int)LOCK_ACCESS_ERR_NOTFOUND;
        }
        if (per->status != (uint8_t)LOCK_ACCESS_PERSON_ACTIVE)
        {
            return (int)LOCK_ACCESS_ERR_CONFLICT; /* 停用人员禁止登记绑定 */
        }
    }
    if (lock_access_card_count(&s_access) >= (uint16_t)LOCK_ACCESS_MAX_CARDS)
    {
        return (int)LOCK_ACCESS_ERR_FULL;
    }
    s_mgmt_active = 1u;
    s_mgmt_op = (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL;
    s_mgmt_stage = 1u; /* 等待贴卡 */
    integ_queue_tts(TTS_ID_CARD_WAIT);
    s_mgmt_user = user_id;
    s_mgmt_deadline = s_last_now + integ_admin_timeout(timeout_ms);
    memset(s_mgmt_last_uid, 0, sizeof(s_mgmt_last_uid));
    s_mgmt_last_uid_len = 0u;
    return 0;
}

int lock_integ_admin_fp_enroll_begin(uint32_t session_id, uint32_t user_id, uint32_t timeout_ms)
{
    uint16_t i;
    uint16_t bit;
    uint16_t page;
    uint32_t tmo;
    int ready;
    int frc;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    if (user_id != 0u)
    {
        const lock_access_person_t *per = lock_access_user_find(&s_access, user_id);
        if ((per == NULL) || (per->status == (uint8_t)LOCK_ACCESS_PERSON_DELETED))
        {
            return (int)LOCK_ACCESS_ERR_NOTFOUND;
        }
        if (per->status != (uint8_t)LOCK_ACCESS_PERSON_ACTIVE)
        {
            return (int)LOCK_ACCESS_ERR_CONFLICT; /* 停用人员禁止登记绑定 */
        }
    }
    if (lock_access_fp_count(&s_access) >= (uint16_t)LOCK_ACCESS_MAX_FPS)
    {
        return (int)LOCK_ACCESS_ERR_FULL;
    }

    memset(s_mgmt_fp_bits, 0, sizeof(s_mgmt_fp_bits));
    for (i = 0u; i < s_access.fp_count; i++)
    {
        page = s_access.fps[i].page;
        if (page <= 999u)
        {
            bit = (uint16_t)(1u << (page % 8u));
            s_mgmt_fp_bits[page / 8u] = (uint8_t)(s_mgmt_fp_bits[page / 8u] | (uint8_t)bit);
        }
    }
    tmo = integ_admin_timeout(timeout_ms);
    frc = fp_auth_admin_enroll_begin(s_mgmt_fp_bits, (uint16_t)sizeof(s_mgmt_fp_bits),
                                     s_last_now, tmo);
    if (frc != 0)
    {
        return (frc == FP_ADMIN_ERR_BUSY) ? (int)LOCK_INTEG_ADMIN_ERR_BUSY
                                          : (int)LOCK_ACCESS_ERR_ARG;
    }
    s_mgmt_active = 1u;
    s_mgmt_op = (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL;
    s_mgmt_stage = 2u; /* 读容量/索引找空闲页 */
    s_mgmt_user = user_id;
    s_mgmt_page = FP_AUTH_PAGE_NONE;
    s_mgmt_deadline = s_last_now + tmo;
    return 0;
}

int lock_integ_admin_fp_delete_begin(uint32_t session_id, uint16_t page, uint32_t timeout_ms)
{
    uint32_t old_user = 0u;
    uint32_t tmo;
    int ready;
    int frc;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if (page > 999u) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    if (lock_access_fp_lookup(&s_access, page, &old_user) == 0)
    {
        return (int)LOCK_ACCESS_ERR_NOTFOUND; /* 02 无该页权限记录：不虚报删除 */
    }
    tmo = integ_admin_timeout(timeout_ms);
    frc = fp_auth_admin_delete_begin(page, s_last_now, tmo);
    if (frc != 0)
    {
        return (frc == FP_ADMIN_ERR_BUSY) ? (int)LOCK_INTEG_ADMIN_ERR_BUSY
                                          : (int)LOCK_ACCESS_ERR_ARG;
    }
    s_mgmt_active = 1u;
    s_mgmt_op = (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE;
    s_mgmt_stage = 9u; /* 删除模块模板 */
    s_mgmt_page = page;
    s_mgmt_user = 0u;
    s_mgmt_deadline = s_last_now + tmo;
    return 0;
}

void lock_integ_admin_cancel(void)
{
    if (s_mgmt_active == 0u)
    {
        return;
    }
    if ((s_mgmt_op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL) ||
        (s_mgmt_op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE))
    {
        fp_auth_admin_cancel(); /* 下一次 poll 返回 CANCELLED */
    }
    else
    {
        integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_CANCELLED);
    }
}

/* 推进异步管理操作（每 tick 在 Input 任务调用；与三种认证共用同一 USART2/读卡器）。 */
static void integ_mgmt_poll(uint32_t now)
{
    uint32_t old_user = 0u;

    if (s_mgmt_active == 0u)
    {
        return;
    }

    if (s_mgmt_op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL)
    {
        if ((int32_t)(now - s_mgmt_deadline) >= 0)
        {
            integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_TIMEOUT);
        }
        return; /* 贴卡捕获在 integ_rfid 中完成 */
    }

    if (s_mgmt_op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL)
    {
        uint16_t page = (uint16_t)FP_AUTH_PAGE_NONE;
        int fr = fp_auth_admin_enroll_poll(now, &page);
        uint8_t st = fp_auth_admin_stage();

        if ((fr == (int)FP_ADMIN_BUSY) && (st == 4u) && (s_mgmt_stage != 4u))
        {
            integ_queue_tts(TTS_ID_FP_REPEAT);
        }
        if (st != 0u) { s_mgmt_stage = st; }
        if (fr == (int)FP_ADMIN_BUSY) { return; }
        if (fr == (int)FP_ADMIN_CANCELLED)
        {
            integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_CANCELLED);
            return;
        }
        if (fr == (int)FP_ADMIN_TIMEOUT)
        {
            integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_TIMEOUT);
            return;
        }
        if (fr != (int)FP_ADMIN_OK)
        {
            integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_MODULE);
            return;
        }
        /* 模块写后核对通过：再登记 02 权限并落盘；仅两者都成功才算成功。 */
        if ((page > 999u) || (lock_access_fp_lookup(&s_access, page, &old_user) != 0))
        {
            integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_MODULE); /* 不覆盖既有权限记录 */
            return;
        }
        {
            lock_access_rc_t rc;
            lock_access_admin_set_online(&s_access, 1);
            rc = lock_access_fp_add(&s_access, page, s_mgmt_user);
            if (rc == LOCK_ACCESS_OK)
            {
                rc = lock_access_flush(&s_access);
                if (rc != LOCK_ACCESS_OK)
                {
                    integ_rollback_from_store(); /* 旧快照无该页权限，模板孤立但不授权 */
                }
            }
            lock_access_admin_set_online(&s_access, 0);
            s_mgmt_page = page;
            integ_mgmt_finish((int)rc);
        }
        return;
    }

    if (s_mgmt_op == (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE)
    {
        int fr = fp_auth_admin_delete_poll(now);
        uint8_t st = fp_auth_admin_stage();

        if (st != 0u) { s_mgmt_stage = st; }
        if (fr == (int)FP_ADMIN_BUSY) { return; }
        if (fr == (int)FP_ADMIN_CANCELLED)
        {
            integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_CANCELLED);
            return;
        }
        if (fr == (int)FP_ADMIN_TIMEOUT)
        {
            integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_TIMEOUT);
            return;
        }
        if (fr != (int)FP_ADMIN_OK)
        {
            integ_mgmt_finish((int)LOCK_INTEG_ADMIN_ERR_MODULE);
            return;
        }
        {
            lock_access_rc_t rc;
            lock_access_admin_set_online(&s_access, 1);
            rc = lock_access_fp_remove(&s_access, s_mgmt_page);
            if (rc == LOCK_ACCESS_OK)
            {
                rc = lock_access_flush(&s_access);
                if (rc != LOCK_ACCESS_OK)
                {
                    integ_rollback_from_store(); /* 权限记录回滚；模板已删不报成功 */
                }
            }
            lock_access_admin_set_online(&s_access, 0);
            integ_mgmt_finish((int)rc);
        }
    }
}

/* ---------------- 各输入源 ---------------- */

static void integ_keypad(uint32_t now)
{
    uint16_t raw;
    uint8_t held;
    key_input_result_t kr;
    key_input_event_t ev;

    raw = bsp_keypad_scan();
    keypad_matrix_feed(&s_mat, raw, &s_mev);
    held = keypad_matrix_held(&s_mat);
    ev = key_input_tick(&s_ki, held, now, &kr);

    switch (ev)
    {
    case KI_EV_SUBMIT:
    {
        uint8_t pin[KEY_INPUT_BUF_MAX];
        uint16_t i;
        int n;
        uint8_t len;

        n = key_input_take_submit(&s_ki, pin, (uint8_t)sizeof(pin));
        len = (n > 0) ? (uint8_t)n : 0u;

        if ((s_access_ok == 0u) || (s_pin_load_err != 0u))
        {
            for (i = 0u; i < (uint16_t)sizeof(pin); i++) { pin[i] = 0u; }
            integ_reject_noauth('P', LOCK_EVENT_METHOD_PIN, now, 0u, 1);
            break;
        }

        if (lock_integ_store_ready() == 0)
        {
            /* 演示/NULL store 路径：普通 PIN 按 02 verifier + 03 策略本地认证；
             * 临时码无持久化依据 → 一律不签发、不核销、不授权（fail-closed）。 */
            lock_pin_verifier_t nv;
            lock_pin_auth_result_t r;
            lock_pin_auth_decision_t dec;
            int has_nv;
            uint8_t nv_len = 0u;

            memset(&r, 0, sizeof(r));
            has_nv = integ_normal_verifier(&nv, &nv_len);
            dec = lock_pin_policy_authorize(&s_pin, pin, len, (has_nv != 0) ? &nv : NULL,
                                            (has_nv != 0) ? nv_len : 0u,
                                            &s_clock, &s_auth, now, &r);
            for (i = 0u; i < (uint16_t)sizeof(pin); i++) { pin[i] = 0u; }

            if (dec == LOCK_PIN_AUTH_NORMAL)
            {
                uint32_t person = 0u;
                int pok = (lock_access_pin_bound_user(&s_access) == 0u);

                s_last_person = person;
                integ_attempt(LOCK_AUTH_METHOD_PIN, 'P', LOCK_EVENT_METHOD_PIN, pok, now,
                              person, 0u, NULL, 0u);
            }
            else if ((dec == LOCK_PIN_AUTH_TEMP_UNLIMITED) ||
                     (dec == LOCK_PIN_AUTH_TEMP_FINITE))
            {
                integ_reject_noauth('T', LOCK_EVENT_METHOD_TEMP, now, 0u, 1);
            }
            else if (dec == LOCK_PIN_AUTH_DENIED)
            {
                s_last_person = 0u;
                integ_attempt(LOCK_AUTH_METHOD_PIN, 'P', LOCK_EVENT_METHOD_PIN, 0, now,
                              0u, 0u, NULL, 0u);
            }
            else
            {
                integ_ignored('P', LOCK_EVENT_METHOD_PIN, now,
                              (dec == LOCK_PIN_AUTH_IGNORED_LOCKED) ? 1 : 0);
            }
            break;
        }
        else
        {
            lock_pin_bridge_result_t res;
            lock_pin_auth_decision_t dec;
            int is_temp;

            memset(&res, 0, sizeof(res));
            dec = lock_pin_bridge_authenticate(&s_bridge, pin, len, &s_clock, &s_auth,
                                               now, &res);
            for (i = 0u; i < (uint16_t)sizeof(pin); i++) { pin[i] = 0u; }

            is_temp = ((dec == LOCK_PIN_AUTH_TEMP_UNLIMITED) ||
                       (dec == LOCK_PIN_AUTH_TEMP_FINITE)) ? 1 : 0;

            if (res.store_error != 0u)
            {
                /* 有限次临时码核销落盘失败/结果未知：不解锁、不 confirm、不计密码失败。 */
                integ_reject_noauth(is_temp ? 'T' : 'P',
                                    is_temp ? LOCK_EVENT_METHOD_TEMP : LOCK_EVENT_METHOD_PIN,
                                    now, 0u, 1);
            }
            else if ((dec == LOCK_PIN_AUTH_TEMP_FINITE) && (lock_integ_store_ready() == 0))
            {
                /* 双保险：有限次授权必须已有真实持久化（只认 granted，不信 decision）。 */
                integ_reject_noauth('T', LOCK_EVENT_METHOD_TEMP, now, 0u, 1);
            }
            else if (res.granted != 0u)
            {
                uint32_t person = 0u;
                int pok = (is_temp != 0) || (lock_access_pin_bound_user(&s_access) == 0u);

                s_last_person = person;
                integ_attempt(LOCK_AUTH_METHOD_PIN, (is_temp != 0) ? 'T' : 'P',
                              is_temp ? LOCK_EVENT_METHOD_TEMP : LOCK_EVENT_METHOD_PIN,
                              pok, now, person, 0u, NULL, 0u);
            }
            else if (dec == LOCK_PIN_AUTH_DENIED)
            {
                s_last_person = 0u;
                integ_attempt(LOCK_AUTH_METHOD_PIN, 'P', LOCK_EVENT_METHOD_PIN, 0, now,
                              0u, 0u, NULL, 0u);
            }
            else
            {
                integ_ignored('P', LOCK_EVENT_METHOD_PIN, now,
                              (dec == LOCK_PIN_AUTH_IGNORED_LOCKED) ? 1 : 0);
            }
            break;
        }
    }
    case KI_EV_APPEND:
    case KI_EV_BACKSPACE:
    case KI_EV_FULL:
        integ_queue_beep(20u); /* 数字/退格短鸣，不复述数字 */
        break;
    case KI_EV_MODE:
    case KI_EV_REPLAY:
        integ_queue_beep(60u);
        break;
    case KI_EV_CANCEL:
    case KI_EV_TIMEOUT:
        integ_queue_beep(80u);
        break;
    case KI_EV_REJECT_MULTI:
        integ_queue_beep(200u);
        break;
    default:
        break;
    }
}

static void integ_finger(uint32_t now)
{
    uint16_t page = FP_AUTH_PAGE_NONE;
    int fr = fp_auth_poll_page(now, &page);

    if (fr == (int)FP_AUTH_OK)
    {
        uint32_t person = 0u;
        uint32_t ref = 0u;
        int found;
        int ok = 0;

        s_last_fp_page = page;
        found = (s_access_ok != 0u) && lock_access_fp_lookup(&s_access, page, &person);
        if (found != 0)
        {
            ok = integ_person_ok(person); /* 停用/失效归属拒绝，不因指纹模板存在而放行 */
            s_last_person = person;
            ref = (page <= 999u) ? (uint32_t)page : 0u;
        }
        else
        {
            person = 0u;
            s_last_person = 0u;
        }
        integ_attempt(LOCK_AUTH_METHOD_FINGER, 'F', LOCK_EVENT_METHOD_FP, ok, now,
                      (found != 0) ? person : 0u, ref, NULL, 0u);
    }
    else if (fr == (int)FP_AUTH_FAIL)
    {
        s_last_person = 0u;
        integ_attempt(LOCK_AUTH_METHOD_FINGER, 'F', LOCK_EVENT_METHOD_FP, 0, now, 0u, 0u, NULL, 0u);
    }
    else
    {
        /* 冷却/处理中/无手指：无动作 */
    }
}

static void integ_rfid(uint32_t now)
{
    bus_req_t req;
    uint8_t present = 0u;
    uint8_t uid[RC522_UID_MAX];
    uint8_t uid_len = 0u;
    rfid_event_t ev;

    memset(&req, 0, sizeof(req));
    memset(uid, 0, sizeof(uid));
    req.op = BUS_OP_RFID_READ_UID;

    if (bus_spi_submit(&req, INTEG_RFID_TIMEOUT_MS) == BUS_SPI_OK)
    {
        if (req.rc == (int32_t)RC522_OK)
        {
            present = 1u;
            uid_len = req.uid_len;
            if (uid_len > RC522_UID_MAX) { uid_len = RC522_UID_MAX; }
            memcpy(uid, req.uid, uid_len);
        }
    }

    ev = rfid_card_feed(&s_card, present, uid, uid_len, now);
    if (ev == RFID_EV_PRESENT)
    {
        uint32_t person = 0u;

        if ((s_mgmt_active != 0u) &&
            (s_mgmt_op == (uint8_t)LOCK_INTEG_ADMIN_OP_CARD_ENROLL))
        {
            /* 管理登记贴卡：捕获当前卡并登记，不触发开锁、不记认证尝试。 */
            lock_access_rc_t rc;

            if ((s_access_ok == 0u) || (lock_integ_store_ready() == 0))
            {
                integ_mgmt_finish((s_access_ok == 0u) ? (int)LOCK_ACCESS_ERR_STATE
                                                       : (int)LOCK_ACCESS_ERR_STORE);
                return;
            }
            lock_access_admin_set_online(&s_access, 1);
            rc = lock_access_card_add(&s_access, uid, uid_len, s_mgmt_user);
            if (rc == LOCK_ACCESS_OK)
            {
                rc = lock_access_flush(&s_access);
                if (rc != LOCK_ACCESS_OK)
                {
                    integ_rollback_from_store(); /* 写盘失败回滚内存新增 */
                }
            }
            lock_access_admin_set_online(&s_access, 0);
            if ((rc == LOCK_ACCESS_OK) && (uid_len >= 4u) && (uid_len <= sizeof(s_mgmt_last_uid)))
            {
                memcpy(s_mgmt_last_uid, uid, uid_len);
                s_mgmt_last_uid_len = uid_len;
            }
            else
            {
                memset(s_mgmt_last_uid, 0, sizeof(s_mgmt_last_uid));
                s_mgmt_last_uid_len = 0u;
            }
            integ_mgmt_finish((int)rc);
            return;
        }
        int have;
        int ok;

        have = (s_access_ok != 0u) && lock_access_card_lookup(&s_access, uid, uid_len, &person);
        ok = (have != 0) && lock_access_card_authorize(&s_access, uid, uid_len);
        if (ok != 0)
        {
            s_last_person = person;
        }
        else
        {
            /* 归属已知但人员停用/失效：拒绝事件仍携带该人员编号；未知卡为 0(null)。 */
            s_last_person = 0u;
        }
        integ_attempt(LOCK_AUTH_METHOD_CARD, 'R', LOCK_EVENT_METHOD_CARD, ok, now,
                      have ? person : 0u, 0u, uid, uid_len);
    }
    /* RFID_EV_REMOVED：移卡不动作。 */
}

static void integ_hall(uint32_t now)
{
    uint8_t raw = bsp_hall_read();
    hall_event_t ev = hall_sensor_feed(&s_hall, raw, now);
    size_t p;

    if (ev == HALL_EV_NEAR)
    {
        /* 演示约定：磁铁靠近=开门 */
        p = ap_str(s_line, sizeof(s_line), 0u, "DOOR open\r\n");
        integ_send_line(p);
        integ_queue_beep(60u);
    }
    else if (ev == HALL_EV_FAR)
    {
        /* 演示约定：磁铁远离=关门 */
        p = ap_str(s_line, sizeof(s_line), 0u, "DOOR closed\r\n");
        integ_send_line(p);
    }
}

/* ---------------- 声光仲裁与输出 ---------------- */

static void integ_update_rgb(uint32_t now, const lock_alert_port_out_t *ao)
{
    lock_auth_state_t as = lock_auth_state(&s_auth);
    rgb_state_t st;
    uint8_t blink;
    uint32_t period;
    uint8_t bits;

    if (ao->lo.rgb == LOCK_ALERT_RGB_RED)
    {
        /* 异常锁定：红灯优先（沿用 600 ms 闪烁）；不因勿扰静音。 */
        if ((s_rgb.state != RGB_ST_DENIED) || (s_rgb.blink != 1u) ||
            (s_rgb.period_ms != INTEG_ALERT_RGB_PERIOD_MS))
        {
            rgb_indicator_set(&s_rgb, RGB_ST_DENIED, 1u, INTEG_ALERT_RGB_PERIOD_MS, now);
        }
        bits = (uint8_t)rgb_indicator_tick(&s_rgb, now);
        bsp_rgb_show_bits(bits);
        return;
    }
    if (ao->lo.rgb == LOCK_ALERT_RGB_YELLOW_BLINK)
    {
        /* 门久开提醒：黄灯 600 ms 周期（亮/灭各 300 ms）；仍为灯提示，不受勿扰静音。 */
        uint8_t on = (uint8_t)((((now / INTEG_YELLOW_HALF_MS) & 1u) == 0u) ? 1u : 0u);
        bsp_rgb_show_bits((on != 0u) ? (uint8_t)RGB_COLOR_YELLOW : (uint8_t)RGB_COLOR_OFF);
        return;
    }

    if (as == LOCK_AUTH_STATE_UNLOCKED)
    {
        st = RGB_ST_UNLOCKED; blink = 0u; period = 0u;
    }
    else if (as == LOCK_AUTH_STATE_DENIED)
    {
        st = RGB_ST_DENIED; blink = 1u; period = 300u;
    }
    else if (as == LOCK_AUTH_STATE_LOCKOUT)
    {
        st = RGB_ST_DENIED; blink = 1u; period = 600u;
    }
    else
    {
        st = RGB_ST_IDLE; blink = 1u; period = 1200u;
    }

    if ((s_rgb.state != st) || (s_rgb.blink != blink) || (s_rgb.period_ms != period))
    {
        rgb_indicator_set(&s_rgb, st, blink, period, now);
    }
    bits = (uint8_t)rgb_indicator_tick(&s_rgb, now);
    bsp_rgb_show_bits(bits);
}

static void integ_apply_feedback(uint32_t now, const lock_alert_port_out_t *ao)
{
    if (ao->lo.beep_owner != LOCK_ALERT_BEEP_NONE)
    {
        /* 04 独占蜂鸣：先清旧普通定时器，避免旧截止截断报警节奏。 */
        beep_timer_clear(&s_beep);
        bsp_beep_set((ao->lo.beep_on != 0u) ? 1 : 0);
        s_pend_beep = 0u;
        s_pend_beep_ms = 0u;
        s_prev_owner = ao->lo.beep_owner;
    }
    else
    {
        if (s_prev_owner != LOCK_ALERT_BEEP_NONE)
        {
            /* 本拍 owner 由非 NONE 回到 NONE：当拍关断报警蜂鸣，交回普通反馈。 */
            bsp_beep_set(0);
            beep_timer_clear(&s_beep);
            s_pend_beep = 0u;
            s_pend_beep_ms = 0u;
        }
        if (s_pend_beep != 0u)
        {
            if (ao->normal_allowed != 0u)
            {
                integ_beep(now, s_pend_beep_ms);
            }
            s_pend_beep = 0u;
            s_pend_beep_ms = 0u;
        }
        if (beep_timer_expired(&s_beep, now) != 0)
        {
            bsp_beep_set(0);
            beep_timer_clear(&s_beep);
        }
        s_prev_owner = LOCK_ALERT_BEEP_NONE;
    }

    if (s_pend_tts_on != 0u)
    {
        if (ao->lo.dnd_silenced == 0u)
        {
            integ_tts(s_pend_tts_id);
        }
        s_pend_tts_on = 0u;
        s_pend_tts_id = 0u;
    }
}

/* ---------------- 入口 ---------------- */

static void integ_init(uint32_t now)
{
    lock_access_rc_t acc_rc;
    int load_rc;

    bsp_keypad_init();
    keypad_matrix_init(&s_mat);
    key_input_init(&s_ki, now);

    bsp_rgb_init();
    rgb_indicator_init(&s_rgb, RGB_ST_IDLE, 1u, 1200u, now);

    bsp_hall_init();
    hall_sensor_init(&s_hall, INTEG_HALL_NEAR_LEVEL, INTEG_HALL_DEBOUNCE, now);

    bsp_usart6_tx_init();
    fp_auth_init();
    s_last_fp_page = FP_AUTH_PAGE_NONE;

    rfid_card_init(&s_card, 2u, now);
    rfid_card_set_debounce(&s_card, 1u, 3u); /* 有卡 1 帧确认，离卡 3 帧防误离 */

    lock_auth_init(&s_auth, now);
    s_event_base_set = 0u;
    lock_event_window_init(&s_evwin); /* 05 事件窗口 */
    s_door_long_active_id = 0u;
    g_integ_ev_err = 0u;

    /* 02 人员/卡/指纹/PIN/临时策略：NULL store=纯内存演示；读失败/格式错误=空+失败关闭。 */
    acc_rc = lock_access_init(&s_access, s_access_store);
    s_access_ok = (acc_rc == LOCK_ACCESS_OK) ? 1u : 0u;
    g_integ_ev_persist_err = 0u;

    /* 装载后恢复设备事件号高水位（05 restore_state）：旧事件号不复用。
     * 高水位来自 02 持久快照（旧快照无 EL 行时默认 0）；非法值由 restore 拒绝并保持空窗口。 */
    {
        lock_event_window_state_t evst;
        memset(&evst, 0, sizeof(evst));
        if (s_access_ok != 0u)
        {
            lock_access_event_high_water_get(&s_access, &evst.last_id, &evst.evicted_through);
        }
        if (lock_event_window_restore_state(&s_evwin, &evst) != LOCK_EVENT_OK)
        {
            evst.last_id = 0u;
            evst.evicted_through = 0u;
            (void)lock_event_window_restore_state(&s_evwin, &evst);
        }
    }

    if (s_access_ok != 0u && s_log_load != NULL)
    {
        if (s_log_load(&s_evwin) != 0)
        {
            g_integ_ev_persist_err++;
            s_access_ok = 0u; /* Never allocate IDs from an unverified journal. */
        }
        else
        {
            (void)lock_access_event_high_water_set(&s_access, s_evwin.last_id,
                                                   s_evwin.evicted_through);
        }
    }

    lock_pin_policy_init(&s_pin, 0);
    lock_pin_bridge_init(&s_bridge, &s_pin, &s_access);
    if ((s_random_bound != 0u) && (s_random.fill != NULL))
    {
        lock_pin_bridge_bind_random(&s_bridge, &s_random);
    }

    /* 从 02 恢复完整策略快照到 03：走 03 受保护工作区入口（栈仅指针级，不占 Input 栈）。 */
    s_pin_load_err = 1u;
    if (s_access_ok != 0u)
    {
        load_rc = lock_pin_bridge_load(&s_bridge);
        if (load_rc == 0) { s_pin_load_err = 0u; }
    }

    lock_alert_port_init(&s_alert, now);
    /* 门未关语音提示：首次稳定开门 5s 即提醒（语音“门未关，请关门”+蜂鸣），其后每 30s 再提醒。 */
    lock_alert_set_long_open(&s_alert.alert, 5000u, 30000u);
    lock_alert_port_bind_sources(&s_alert, &s_hall, &s_auth);
    lock_alert_port_set_time_of_day(&s_alert, s_local_time_known, s_local_hour,
                                    s_local_minute);
    lock_alert_port_set_dnd(&s_alert, s_dnd_mode);
    lock_alert_port_set_event_sink(&s_alert, integ_alert_sink, NULL);

    s_last_person = 0u;
    s_clock.unix_sec = 0u;
    s_clock.trusted = 0u;
    s_pend_beep = 0u;
    s_pend_beep_ms = 0u;
    s_pend_tts_on = 0u;
    s_pend_tts_id = 0u;
    s_prev_owner = LOCK_ALERT_BEEP_NONE;
    beep_timer_init(&s_beep);
    bsp_beep_set(0);

    s_mgmt_active = 0u;
    s_mgmt_op = 0u;
    s_mgmt_stage = 0u;
    s_mgmt_last_rc = 0;
    s_mgmt_user = 0u;
    s_mgmt_deadline = 0u;
    s_mgmt_page = (uint16_t)FP_AUTH_PAGE_NONE;
    s_mgmt_last_page = (uint16_t)LOCK_INTEG_ADMIN_PAGE_NONE;
    memset(s_mgmt_last_uid, 0, sizeof(s_mgmt_last_uid));
    s_mgmt_last_uid_len = 0u;

    g_integ_inited = 1u;
    {
        size_t p = ap_str(s_line, sizeof(s_line), 0u, "INT READY\r\n");
        integ_send_line(p);
    }
    integ_report_cfg();
    integ_tts((uint8_t)TTS_ID_WELCOME);
}

void lock_integ_debug_snapshot(lock_auth_t *auth_out, hall_sensor_t *hall_out)
{
    if (auth_out != NULL) { *auth_out = s_auth; }
    if (hall_out != NULL) { *hall_out = s_hall; }
}

uint16_t lock_integ_last_finger_page(void)
{
    return s_last_fp_page;
}

uint32_t lock_integ_last_person(void)
{
    return s_last_person;
}

uint32_t lock_integ_event_count(void)
{
    return (uint32_t)lock_event_window_count(&s_evwin);
}

/* 只读统计窗口中指定结果（LOCK_EVENT_RESULT_OK/DENY）的条数；供测试与 05 对账。
 * 仅统计认证事件：门久开 ALERT（result 亦为 OK）不计入，避免被误当 UNLOCK/DENY。 */
uint32_t lock_integ_event_result_count(uint8_t result)
{
    lock_event_t e;
    uint32_t i;
    uint32_t n = (uint32_t)lock_event_window_count(&s_evwin);
    uint32_t cnt = 0u;

    for (i = 0u; i < n; i++)
    {
        if (lock_event_window_peek_at(&s_evwin, i, &e) == 0 && e.result == result &&
            (lock_event_is_door_long(&e) == 0))
        {
            cnt++;
        }
    }
    return cnt;
}

/* 只读按索引读取窗口事件（转发 lock_event_window_peek_at），供 05 回放对账。 */
int lock_integ_event_peek_at(uint32_t index, lock_event_t *out)
{
    return lock_event_window_peek_at(&s_evwin, index, out);
}
void lock_integ_set_access_store(const lock_access_store_t *store)
{
    /* 仅用于 SIM/未来板端在初始化前注入；初始化后替换不热重载。 */
    s_access_store = store;
}

int lock_integ_store_ready(void)
{
    if (s_access_ok == 0u) { return 0; }
    if (lock_access_persistent_mode(&s_access) == 0) { return 0; }
    if ((s_access_store == NULL) || (s_access_store->write == NULL)) { return 0; }
    return 1;
}

int lock_integ_pin_load_failed(void)
{
    return (s_pin_load_err != 0u) ? 1 : 0;
}

int lock_integ_random_bound(void)
{
    return (s_random_bound != 0u) ? 1 : 0;
}

/* ---- 维护/管理入口（本机维护与主机测试/SIM；不进按键轮询路径） ---- */

void lock_integ_bind_random(const lock_pin_random_if_t *random)
{
    if ((random == NULL) || (random->fill == NULL))
    {
        s_random_bound = 0u;
        memset(&s_random, 0, sizeof(s_random));
        return;
    }
    s_random = *random;
    s_random_bound = 1u;
    if (s_bridge.pin != NULL)
    {
        lock_pin_bridge_bind_random(&s_bridge, &s_random);
    }
}

void lock_integ_set_clock(uint32_t unix_sec, uint8_t trusted)
{
    s_clock.unix_sec = unix_sec;
    s_clock.trusted = ((unix_sec != 0u) && (trusted != 0u)) ? 1u : 0u;
}

void lock_integ_set_local_time(uint8_t time_known, uint8_t hour, uint8_t minute)
{
    if ((hour > 23u) || (minute > 59u))
    {
        time_known = 0u;
        hour = 0u;
        minute = 0u;
    }
    s_local_time_known = (time_known != 0u) ? 1u : 0u;
    s_local_hour = hour;
    s_local_minute = minute;
    if (g_integ_inited != 0u)
    {
        lock_alert_port_set_time_of_day(&s_alert, s_local_time_known, s_local_hour,
                                        s_local_minute);
    }
}

void lock_integ_set_dnd(uint8_t mode)
{
    if (mode > (uint8_t)LOCK_ALERT_DND_AUTO) { return; }
    s_dnd_mode = (lock_alert_dnd_t)mode;
    if (g_integ_inited != 0u)
    {
        lock_alert_port_set_dnd(&s_alert, s_dnd_mode);
    }
}

int lock_integ_temp_add(const char *pin_text, uint32_t expire_sec, uint16_t max_uses,
                        char *ref_out, uint32_t ref_cap)
{
    uint8_t digits[LOCK_PIN_MAX_LEN];
    size_t len;
    uint16_t i;
    lock_pin_temp_status_t st;
    lock_access_rc_t store_rc = LOCK_ACCESS_ERR_STORE;
    lock_pin_temp_view_t created;

    if ((pin_text == NULL) || (ref_out == NULL) ||
        (ref_cap < (uint32_t)(LOCK_ACCESS_TEMP_REF_LEN + 1u)))
    {
        return (int)LOCK_PIN_TEMP_ERR_PARAM;
    }
    len = strlen(pin_text);
    if ((len < (size_t)LOCK_PIN_MIN_LEN) || (len > (size_t)LOCK_PIN_MAX_LEN))
    {
        return (int)LOCK_PIN_TEMP_ERR_PARAM;
    }
    memset(digits, 0, sizeof(digits));
    for (i = 0u; i < (uint16_t)len; i++)
    {
        if ((pin_text[i] < '0') || (pin_text[i] > '9'))
        {
            memset(digits, 0, sizeof(digits));
            return (int)LOCK_PIN_TEMP_ERR_PARAM;
        }
        digits[i] = (uint8_t)(pin_text[i] - '0');
    }
    if (s_access_ok == 0u)
    {
        memset(digits, 0, sizeof(digits));
        return (int)LOCK_ACCESS_ERR_STATE;
    }
    if (lock_integ_store_ready() == 0)
    {
        memset(digits, 0, sizeof(digits));
        return (int)LOCK_ACCESS_ERR_STORE; /* 演示/NULL store：禁止签发临时码 */
    }
    if ((s_random_bound == 0u) || (s_random.fill == NULL))
    {
        memset(digits, 0, sizeof(digits));
        return (int)LOCK_PIN_TEMP_ERR_RANDOM; /* 未绑定真实随机源：禁止签发 */
    }

    memset(&created, 0, sizeof(created));
    lock_access_admin_set_online(&s_access, 1);
    st = lock_pin_bridge_temp_add(&s_bridge, digits, (uint8_t)len,
                                  expire_sec, max_uses, &s_clock, &created, &store_rc);
    lock_access_admin_set_online(&s_access, 0);
    memset(digits, 0, sizeof(digits));

    if (st != LOCK_PIN_TEMP_OK) { return (int)st; }
    if (store_rc != LOCK_ACCESS_OK) { return (int)store_rc; } /* 双返回值：落盘失败不得当成功 */

    i = 0u;
    while ((i < (uint16_t)LOCK_ACCESS_TEMP_REF_LEN) && (created.ref[i] != '\0'))
    {
        ref_out[i] = created.ref[i];
        i++;
    }
    ref_out[i] = '\0';
    return 0;
}

int lock_integ_temp_del(const char *ref)
{
    lock_pin_temp_status_t st;
    lock_access_rc_t store_rc = LOCK_ACCESS_OK;

    if ((ref == NULL) || (strlen(ref) != (size_t)LOCK_ACCESS_TEMP_REF_LEN))
    {
        return (int)LOCK_PIN_TEMP_ERR_PARAM;
    }
    if (s_access_ok == 0u) { return (int)LOCK_ACCESS_ERR_STATE; }
    if (lock_integ_store_ready() == 0) { return (int)LOCK_ACCESS_ERR_STORE; }

    lock_access_admin_set_online(&s_access, 1);
    st = lock_pin_bridge_temp_del(&s_bridge, ref, &store_rc);
    lock_access_admin_set_online(&s_access, 0);

    if (st != LOCK_PIN_TEMP_OK) { return (int)st; }
    if (store_rc != LOCK_ACCESS_OK) { return (int)store_rc; }
    return 0;
}

int lock_integ_set_peek(int enabled)
{
    int rc;

    if (s_access_ok == 0u) { return (int)LOCK_ACCESS_ERR_STATE; }
    if (lock_integ_store_ready() == 0) { return (int)LOCK_ACCESS_ERR_STORE; }

    lock_access_admin_set_online(&s_access, 1);
    rc = lock_pin_bridge_set_peek(&s_bridge, enabled);
    lock_access_admin_set_online(&s_access, 0);
    return rc;
}

int lock_integ_get_peek(void)
{
    return lock_pin_policy_get_peek(&s_pin);
}

uint32_t lock_integ_temp_count(void)
{
    return (uint32_t)lock_pin_policy_count(&s_pin);
}

int lock_integ_user_add_with_id(uint32_t user_id, const char *name)
{
    lock_access_rc_t rc;

    if (s_access_ok == 0u) { return (int)LOCK_ACCESS_ERR_STATE; }
    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_user_add_with_id(&s_access, user_id, name);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        /* 新建人员失败回滚由 user_delete 可能触发解绑；仅在首次新增落盘失败时撤销新增槽位。 */
        if (rc != LOCK_ACCESS_OK) { (void)lock_access_user_delete(&s_access, user_id); }
    }
    lock_access_admin_set_online(&s_access, 0);
    return (int)rc;
}

int lock_integ_card_add_uid(const uint8_t *uid, uint8_t uid_len, uint32_t user_id)
{
    lock_access_rc_t rc;

    if (s_access_ok == 0u) { return (int)LOCK_ACCESS_ERR_STATE; }
    if (lock_integ_store_ready() == 0) { return (int)LOCK_ACCESS_ERR_STORE; }
    if (uid == NULL) { return (int)LOCK_ACCESS_ERR_ARG; }

    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_card_add(&s_access, uid, uid_len, user_id);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK)
        {
            /* 落盘失败：回滚内存新增，保持与旧快照一致，不把未落盘凭据当可用。 */
            (void)lock_access_card_remove(&s_access, uid, uid_len);
        }
    }
    lock_access_admin_set_online(&s_access, 0);
    return (int)rc;
}

int lock_integ_card_remove_uid(const uint8_t *uid, uint8_t uid_len)
{
    uint32_t old_user = 0u;
    lock_access_rc_t rc;

    if (s_access_ok == 0u) { return (int)LOCK_ACCESS_ERR_STATE; }
    if (lock_integ_store_ready() == 0) { return (int)LOCK_ACCESS_ERR_STORE; }
    if (uid == NULL) { return (int)LOCK_ACCESS_ERR_ARG; }
    (void)lock_access_card_lookup(&s_access, uid, uid_len, &old_user);

    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_card_remove(&s_access, uid, uid_len);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if (rc != LOCK_ACCESS_OK)
        {
            /* 落盘失败：回滚内存删除，保持与旧快照一致，撤销不报成功。 */
            (void)lock_access_card_add(&s_access, uid, uid_len, old_user);
        }
    }
    lock_access_admin_set_online(&s_access, 0);
    return (int)rc;
}

int lock_integ_fp_remove_page(uint16_t page)
{
    uint32_t old_user = 0u;
    int found;
    lock_access_rc_t rc;

    if (s_access_ok == 0u) { return (int)LOCK_ACCESS_ERR_STATE; }
    if (lock_integ_store_ready() == 0) { return (int)LOCK_ACCESS_ERR_STORE; }
    found = lock_access_fp_lookup(&s_access, page, &old_user);

    lock_access_admin_set_online(&s_access, 1);
    rc = lock_access_fp_remove(&s_access, page);
    if (rc == LOCK_ACCESS_OK)
    {
        rc = lock_access_flush(&s_access);
        if ((rc != LOCK_ACCESS_OK) && (found != 0))
        {
            (void)lock_access_fp_add(&s_access, page, old_user);
        }
    }
    lock_access_admin_set_online(&s_access, 0);
    return (int)rc;
}

void lock_integ_loop(uint32_t loopn, uint32_t now_ms)
{
    lock_alert_port_out_t ao;

    if (loopn < INTEG_INIT_LOOP)
    {
        return;
    }
    if (loopn == INTEG_INIT_LOOP)
    {
        integ_init(now_ms);
    }
    s_last_now = now_ms;

    integ_keypad(now_ms);

    integ_mgmt_poll(now_ms);
    if ((s_mgmt_active == 0u) ||
        ((s_mgmt_op != (uint8_t)LOCK_INTEG_ADMIN_OP_FP_ENROLL) &&
         (s_mgmt_op != (uint8_t)LOCK_INTEG_ADMIN_OP_FP_DELETE)))
    {
        integ_finger(now_ms);
    }

    if ((loopn % INTEG_RFID_PERIOD) == 0u)
    {
        integ_rfid(now_ms);
    }

    integ_hall(now_ms);

    (void)lock_auth_tick(&s_auth, now_ms); /* 处理 5 s 回锁 / 2 s 拒绝 / 60 s 解锁到期 */

    /* 04 仲裁门久开/锁定报警/勿扰：本拍读取门态与 lock_auth 完整状态。 */
    memset(&ao, 0, sizeof(ao));
    lock_alert_port_tick(&s_alert, now_ms, &ao);
    integ_update_rgb(now_ms, &ao);
    integ_apply_feedback(now_ms, &ao);

    if ((loopn % 100u) == 50u) /* 每 1 s，与心跳(loopn%100==0)错开 */
    {
        integ_report_status();
    }
}
/* ---- 联网层只读快照 / 事件窗口 / 事件号预留（板端 v6 链路接线） ---- */

int lock_integ_net_list(int fp, int cursor, lock_credential_page_t *out)
{
    uint16_t j;
    if ((out == NULL) || (g_integ_inited == 0u) || (s_access_ok == 0u) ||
        (cursor < -1) || (cursor > (fp ? 999 : 255))) { return -1; }
    out->count = 0u;
    if (!fp)
    {
        for (j = (uint16_t)((cursor < 0) ? 0 : cursor);
             (j < s_access.card_count) && (out->count < LOCK_CARD_BATCH); j++)
        {
            const lock_access_card_t *c = &s_access.cards[j];
            lock_credential_item_t *row = &out->items[out->count++];
            if (c->uid_len > sizeof(row->uid)) { return -1; }
            memcpy(row->uid, c->uid, c->uid_len);
            row->uid_len = c->uid_len;
            row->user_id = c->user_id;
        }
        return 0;
    }
    /* Enrollment order is arbitrary. Keep the smallest 20 pages above cursor. */
    for (j = 0u; j < s_access.fp_count; j++)
    {
        const lock_access_fp_t *f = &s_access.fps[j];
        unsigned k = out->count;
        if ((int)f->page <= cursor) { continue; }
        while ((k > 0u) && (out->items[k - 1u].page > f->page))
        {
            if (k < LOCK_FP_BATCH) { out->items[k] = out->items[k - 1u]; }
            k--;
        }
        if (k < LOCK_FP_BATCH)
        {
            out->items[k].page = f->page;
            out->items[k].user_id = f->user_id;
            if (out->count < LOCK_FP_BATCH) { out->count++; }
        }
    }
    return 0;
}

int lock_integ_net_snapshot(lock_integ_net_snapshot_t *out)
{
    if (out == NULL)
    {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if ((g_integ_inited == 0u) || (s_access_ok == 0u))
    {
        return -1; /* 业务尚未初始化或凭据加载失败：不得当作就绪 */
    }
    /* 协议状态码（docs/04 §4.1 0..8）≠ lock_auth 内部枚举（0 待机/1 已开锁/2 拒绝/3 锁定），
     * 必须在此映射后再经 port_stat 进入 STAT，否则网关/页面会把锁定误显示为“验证指纹”。 */
    switch (lock_auth_state(&s_auth))
    {
        case LOCK_AUTH_STATE_UNLOCKED: out->state = 4u; break; /* 已开锁 */
        case LOCK_AUTH_STATE_DENIED:   out->state = 5u; break; /* 验证失败 */
        case LOCK_AUTH_STATE_LOCKOUT:  out->state = 8u; break; /* 本地锁定 */
        default:                       out->state = 0u; break; /* 待机 */
    }
    out->cards = lock_access_card_count(&s_access);
    out->fps = lock_access_fp_count(&s_access);
    out->pin_bound_user = lock_access_pin_bound_user(&s_access);
    /* 管理员持久摘要（未持久化时 admin_set=0，Net 层回退编译期默认）。只读拷贝，不落日志。 */
    {
        uint8_t sl = 0u;
        uint8_t hl = 0u;
        int is_set = 0;
        if (lock_access_admin_cred_get(&s_access, out->admin_salt, &sl,
                                       out->admin_hash, &hl, &out->admin_iter, &is_set) == LOCK_ACCESS_OK)
        {
            out->admin_salt_len = sl;
            out->admin_hash_len = hl;
            out->admin_set = (uint8_t)((is_set != 0) ? 1u : 0u);
        }
    }
    return 0;
}

int lock_integ_event_sync_base(uint64_t after_id)
{
    uint32_t j;
    if ((g_integ_inited == 0u) || (s_access_ok == 0u) ||
        (after_id >= LOCK_EVENT_ID_MAX)) { return -1; }
    if ((s_access_store != NULL) || (s_event_base_set != 0u))
    {
        /* Neither a reconnect nor a gateway may rewrite committed sequence numbers. */
        return (after_id > s_evwin.last_id) ? -1 : 0;
    }
    if (s_evwin.last_id >= LOCK_EVENT_ID_MAX - after_id) { return -1; }
    /* No event has been published before the first SYNC. Preserve gaps and order. */
    for (j = 0u; j < s_evwin.count; j++)
    {
        uint32_t slot = (s_evwin.first + j) % LOCK_EVENT_WINDOW_CAPACITY;
        s_evwin.entries[slot].id += after_id;
    }
    if (s_evwin.evicted_through != 0u) { s_evwin.evicted_through += after_id; }
    s_evwin.last_id += after_id;
    s_event_base_set = 1u;
    return 0;
}

lock_event_window_t *lock_integ_event_window(void)
{
    return &s_evwin;
}

int lock_integ_event_reserve(uint64_t *id_out)
{
    uint64_t next;

    if ((id_out == NULL) || (g_integ_inited == 0u))
    {
        return -1;
    }
    if (s_evwin.last_id >= LOCK_EVENT_ID_MAX)
    {
        return -1;
    }
    next = s_evwin.last_id + 1u;
    s_evwin.last_id = next;
    /* 与认证事件一致：持久化就绪时推进高水位，避免重启后事件号复用；未就绪不写 Flash。 */
    if (lock_integ_store_ready() != 0)
    {
        lock_event_window_state_t st;
        uint64_t old_last;
        uint64_t old_ev;

        lock_event_window_export_state(&s_evwin, &st);
        lock_access_event_high_water_get(&s_access, &old_last, &old_ev);
        if (lock_access_event_high_water_set(&s_access, st.last_id, st.evicted_through) != LOCK_ACCESS_OK)
        {
            s_evwin.last_id = next - 1u;
            g_integ_ev_persist_err++;
            return -1;
        }
        if (lock_access_flush(&s_access) != LOCK_ACCESS_OK)
        {
            (void)lock_access_event_high_water_set(&s_access, old_last, old_ev);
            s_evwin.last_id = next - 1u;
            g_integ_ev_persist_err++;
            return -1;
        }
    }
    *id_out = next;
    return 0;
}

/* ---------------- TEMPPW / MODE 板端管理入口（v0.4.0 C 接入；docs/43 §3） ----------------
 * 与 1..7 管理入口一致：先经守卫校验会话与操作权限，均在 Input 任务上下文串行执行。
 * 查询类仅读内存（不落盘），但录入进行中按协议只接受 PING/STAT，故返回 BUSY；
 * 写入类要求持久化就绪，内存变更后落盘，失败回滚并返回负值，不报成功。
 * 返回：0 成功；>0 TEMPPW 业务状态；<0 lock_access_rc_t / LOCK_INTEG_ADMIN_ERR_*。 */

static int integ_query_ready(uint32_t session_id, uint8_t op)
{
    if (integ_admin_authorized(session_id, op) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    if (s_mgmt_active != 0u)
    {
        return (int)LOCK_INTEG_ADMIN_ERR_BUSY; /* 录入期间只接受 PING/STAT（docs/04 §3） */
    }
    if ((s_access_ok == 0u) || (s_pin_load_err != 0u))
    {
        return (int)LOCK_ACCESS_ERR_STATE; /* 凭据/策略未就绪：不把未就绪当可用 */
    }
    return 0;
}

int lock_integ_admin_mode_peek_get(uint32_t session_id, int *enabled)
{
    int ready;

    if (enabled == NULL) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_query_ready(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET);
    if (ready != 0) { return ready; }
    *enabled = (lock_integ_get_peek() != 0) ? 1 : 0;
    return 0;
}

int lock_integ_admin_mode_peek_set(uint32_t session_id, int enabled)
{
    int ready;
    int rc;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    rc = lock_integ_set_peek((enabled != 0) ? 1 : 0); /* 复用落盘+回滚桥接 */
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET, rc);
    return rc;
}

int lock_integ_admin_temp_add(uint32_t session_id, const char *pin_text,
                              uint32_t expire_sec, uint16_t max_uses,
                              char *ref_out, uint32_t ref_cap)
{
    int ready;
    int rc;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_ADD) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    /* 复用 lock_integ_temp_add：内部校验长度/随机源/可信时间，并落盘（无 store/无随机源拒绝签发）。 */
    rc = lock_integ_temp_add(pin_text, expire_sec, max_uses, ref_out, ref_cap);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_ADD, rc);
    return rc;
}

int lock_integ_admin_temp_list(uint32_t session_id, uint16_t *count)
{
    int ready;

    if (count == NULL) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_query_ready(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_LIST);
    if (ready != 0) { return ready; }
    /* 先按可信时钟清理过期/耗尽项再计数（time 不可信时仅按耗尽清理）。 */
    *count = (uint16_t)lock_pin_bridge_temp_count(&s_bridge, &s_clock);
    return 0;
}

int lock_integ_admin_temp_get(uint32_t session_id, uint8_t index, lock_pin_temp_view_t *out)
{
    int ready;
    int got;

    if (out == NULL) { return (int)LOCK_ACCESS_ERR_ARG; }
    ready = integ_query_ready(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_GET);
    if (ready != 0) { return ready; }
    got = lock_pin_bridge_temp_get(&s_bridge, &s_clock, index, out);
    if (got == 0) { return (int)LOCK_ACCESS_ERR_NOTFOUND; } /* 索引越界/不存在 */
    return 0;
}

int lock_integ_admin_temp_del(uint32_t session_id, const char *ref)
{
    int ready;
    int rc;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_DEL) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }
    rc = lock_integ_temp_del(ref); /* 复用按 ref 删除+落盘+失败回滚 */
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_DEL, rc);
    return rc;
}

int lock_integ_admin_temp_clear(uint32_t session_id)
{
    int ready;
    lock_access_rc_t rc;

    if (integ_admin_authorized(session_id, (uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_CLR) == 0)
    {
        return (int)LOCK_ACCESS_ERR_AUTH;
    }
    ready = integ_admin_ready();
    if (ready != 0) { return ready; }

    lock_access_admin_set_online(&s_access, 1);
    rc = lock_pin_bridge_temp_clear(&s_bridge); /* 仅清临时码并落盘，失败已从 02 重新 load 回滚 */
    lock_access_admin_set_online(&s_access, 0);
    integ_report_mgmt((uint8_t)LOCK_INTEG_ADMIN_OP_TEMP_CLR, (int)rc);
    return (int)rc;
}

#endif /* LOCK_INTEG */
