#ifdef LOCK_INTEG
/*
 * P0 离线整机集成编排实现（仅 LOCK_INTEG 构建）。说明见 lock_integ.h。
 *
 * 组织：Input 任务每 10 ms 调 lock_integ_loop()，内部各外设均为非阻塞：
 *   - 键盘：物理扫描 + 消抖 + PIN 输入状态机，SUBMIT 时比对默认 PIN；
 *   - 指纹：fp_auth_poll 非阻塞状态机，命中/不匹配给出结论；
 *   - RFID：每 5 个 tick（50 ms）经 Bus 任务读一次卡（Bus 优先级高于本任务，事务几毫秒返回）；
 *   - 霍尔：每 tick 读一次，30 ms 去抖，仅提示门态（演示约定：磁铁靠近=开门、远离=关门）；
 *   - 输出：RGB 按认证状态显示，蜂鸣按结果短/长鸣，TTS 播固定提示，串口输出脱敏事件行。
 * 三种认证共用 lock_auth 裁决；开锁经 rtos_app_notify_unlock 交给 Lock 任务（5 s 自动回锁）。
 */
#include <stddef.h>
#include <string.h>
#include "h1_io.h"
#include "rtos_app.h"
#include "bsp_keypad.h"
#include "keypad_matrix.h"
#include "key_input.h"
#include "lock_auth.h"
#include "lock_cred.h"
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
#include "lock_access.h"        /* 02：人员/卡/指纹页归属查询（旁路，不改开锁裁决） */
#include "lock_event_window.h"  /* 05：离线认证事件窗口（记录成功/拒绝） */

#define INTEG_INIT_LOOP       20U    /* 启动约 200 ms 后初始化外设（与其它 M2 镜像一致） */
#define INTEG_RFID_PERIOD     5U     /* 每 5×10 ms = 50 ms 读一次卡 */
#define INTEG_RFID_TIMEOUT_MS 150U   /* 单次 Bus 事务等待上限（正常 <50 ms） */
#define INTEG_HALL_NEAR_LEVEL 0U     /* 靠近=低电平（与 M2_HALL 实板一致）；演示语义：靠近=开门 */
#define INTEG_HALL_DEBOUNCE   30U    /* 30 ms 三帧去抖 */

volatile uint32_t g_integ_inited;
volatile uint32_t g_integ_attempts;
volatile uint32_t g_integ_ok;
volatile uint32_t g_integ_deny;

static keypad_matrix_t  s_mat;
static keypad_events_t  s_mev;
static key_input_t      s_ki;
static lock_auth_t      s_auth;
static rfid_card_t      s_card;
static rgb_indicator_t  s_rgb;
static hall_sensor_t    s_hall;
static beep_timer_t     s_beep;
static uint16_t         s_last_fp_page;  /* 最近一次指纹命中页号（FP_AUTH_PAGE_NONE=无） */

/* ---- 02/05 集成实例（旁路观测：人员归属 + 事件记录；不改变 lock_auth 开锁裁决）---- */
static lock_access_t       s_access;
static lock_event_window_t s_evwin;
static uint32_t            s_last_person;         /* 最近认证归属人员（0=未绑定） */
static const lock_access_store_t *s_access_store; /* 可选注入（SIM/未来）；NULL=纯内存演示 */

static uint8_t integ_event_method(lock_auth_method_t m)
{
    if (m == LOCK_AUTH_METHOD_PIN) { return (uint8_t)LOCK_EVENT_METHOD_PIN; }
    if (m == LOCK_AUTH_METHOD_FINGER) { return (uint8_t)LOCK_EVENT_METHOD_FP; }
    return (uint8_t)LOCK_EVENT_METHOD_CARD;
}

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

static char integ_method_char(lock_auth_method_t m)
{
    if (m == LOCK_AUTH_METHOD_PIN) { return 'P'; }
    if (m == LOCK_AUTH_METHOD_FINGER) { return 'F'; }
    return 'R';
}

static void integ_report_attempt(lock_auth_method_t m, int ok, uint32_t now)
{
    size_t p = 0u;

    (void)now;
    p = ap_str(s_line, sizeof(s_line), p, "IA m=");
    if ((p + 1u) < sizeof(s_line)) { s_line[p] = integ_method_char(m); }
    p++;
    p = ap_str(s_line, sizeof(s_line), p, ok != 0 ? " ok=1" : " ok=0");
    p = ap_str(s_line, sizeof(s_line), p, " fail=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_auth_fail_count(&s_auth));
    p = ap_str(s_line, sizeof(s_line), p, " st=");
    p = ap_u32(s_line, sizeof(s_line), p, (uint32_t)lock_auth_state(&s_auth));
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

/* ---------------- 声光反馈 ---------------- */

static void integ_beep(uint32_t now, uint32_t ms)
{
    bsp_beep_set(1);
    beep_timer_start(&s_beep, now, ms);
}

static void integ_tts(uint8_t id)
{
    const tts_catalog_entry_t *e = tts_catalog_lookup(id);

    if (e != NULL)
    {
        (void)bsp_usart6_tx_send(e->payload, (uint32_t)e->len);
    }
}

/* ---------------- 认证裁决与反馈 ---------------- */

static void integ_attempt(lock_auth_method_t m, int credential_ok, uint32_t now, uint32_t person)
{
    int fired;

    g_integ_attempts++;
    fired = lock_auth_attempt(&s_auth, m, credential_ok, now);

    if (fired != 0)
    {
        /* 触发一次开锁：通知 Lock 任务点亮模拟输出（其内部 5 s 自动回锁、期内重复不续期）。 */
        (void)rtos_app_notify_unlock((uint32_t)m);
        g_integ_ok++;
        integ_beep(now, 200u);
        integ_tts((uint8_t)TTS_ID_UNLOCKED);
    }
    else if (credential_ok != 0)
    {
        /* 解锁窗口内重复正确凭据：不续期、不重复反馈。 */
    }
    else if (lock_auth_is_locked_out(&s_auth) != 0)
    {
        g_integ_deny++;
        integ_beep(now, 600u);
        integ_tts((uint8_t)TTS_ID_LOCKED);
    }
    else
    {
        g_integ_deny++;
        integ_beep(now, 400u);
        integ_tts((uint8_t)TTS_ID_DENIED);
    }
    (void)lock_event_window_record(&s_evwin, (uint64_t)now, integ_event_method(m), person, 0u,
        (credential_ok != 0) ? (uint8_t)LOCK_EVENT_RESULT_OK : (uint8_t)LOCK_EVENT_RESULT_DENY,
        0u); /* SIM/板端无 RTC：time_trusted=0，occurred 用单调毫秒 */
    integ_report_attempt(m, credential_ok, now);
}

/* ---------------- 各输入源 ---------------- */

static void integ_keypad(uint32_t now)
{
    uint16_t raw;
    uint8_t held;
    key_input_result_t kr;
    key_input_event_t ev;
    uint16_t i;

    raw = bsp_keypad_scan();
    keypad_matrix_feed(&s_mat, raw, &s_mev);
    held = keypad_matrix_held(&s_mat);
    ev = key_input_tick(&s_ki, held, now, &kr);

    switch (ev)
    {
    case KI_EV_SUBMIT:
    {
        uint8_t pin[KEY_INPUT_BUF_MAX];
        int n = key_input_take_submit(&s_ki, pin, (uint8_t)sizeof(pin));
        int ok = lock_cred_pin_match(pin, (uint8_t)((n > 0) ? n : 0));
        for (i = 0u; i < (uint16_t)sizeof(pin); i++) { pin[i] = 0u; } /* 立即清零，PIN 不留存 */
        integ_attempt(LOCK_AUTH_METHOD_PIN, ok, now, 0u);
        break;
    }
    case KI_EV_APPEND:
    case KI_EV_BACKSPACE:
    case KI_EV_FULL:
        integ_beep(now, 20u); /* 数字/退格短鸣，不复述数字 */
        break;
    case KI_EV_MODE:
    case KI_EV_REPLAY:
        integ_beep(now, 60u);
        break;
    case KI_EV_CANCEL:
    case KI_EV_TIMEOUT:
        integ_beep(now, 80u);
        break;
    case KI_EV_REJECT_MULTI:
        integ_beep(now, 200u);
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
        s_last_fp_page = page;
        (void)lock_access_fp_lookup(&s_access, page, &person); /* 命中页号→人员归属（02）*/
        s_last_person = person;
        integ_attempt(LOCK_AUTH_METHOD_FINGER, 1, now, person);
    }
    else if (fr == (int)FP_AUTH_FAIL)
    {
        integ_attempt(LOCK_AUTH_METHOD_FINGER, 0, now, 0u);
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
        int ok = lock_cred_card_match(uid, uid_len);
        (void)lock_access_card_lookup(&s_access, uid, uid_len, &person); /* 卡→人员归属（02）*/
        s_last_person = person;
        integ_attempt(LOCK_AUTH_METHOD_CARD, ok, now, person);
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
        integ_beep(now, 60u);
    }
    else if (ev == HALL_EV_FAR)
    {
        /* 演示约定：磁铁远离=关门 */
        p = ap_str(s_line, sizeof(s_line), 0u, "DOOR closed\r\n");
        integ_send_line(p);
    }
}

/* ---------------- RGB 显示（按认证状态） ---------------- */

static void integ_update_rgb(uint32_t now)
{
    lock_auth_state_t as = lock_auth_state(&s_auth);
    rgb_state_t st;
    uint8_t blink;
    uint32_t period;
    uint8_t bits;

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

/* ---------------- 入口 ---------------- */

static void integ_init(uint32_t now)
{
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
    (void)lock_access_init(&s_access, s_access_store); /* 02 人员/凭据（NULL store=内存演示）*/
    lock_event_window_init(&s_evwin);                  /* 05 事件窗口 */
    s_last_person = 0u;
    beep_timer_init(&s_beep);
    bsp_beep_set(0);

    g_integ_inited = 1u;
    {
        size_t p = ap_str(s_line, sizeof(s_line), 0u, "INT READY\r\n");
        integ_send_line(p);
    }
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

void lock_integ_set_access_store(const lock_access_store_t *store)
{
    s_access_store = store;
}

void lock_integ_loop(uint32_t loopn, uint32_t now_ms)
{
    if (loopn < INTEG_INIT_LOOP)
    {
        return;
    }
    if (loopn == INTEG_INIT_LOOP)
    {
        integ_init(now_ms);
    }

    integ_keypad(now_ms);

    integ_finger(now_ms);

    if ((loopn % INTEG_RFID_PERIOD) == 0u)
    {
        integ_rfid(now_ms);
    }

    integ_hall(now_ms);

    (void)lock_auth_tick(&s_auth, now_ms); /* 处理 5 s 回锁 / 2 s 拒绝 / 60 s 解锁到期 */
    integ_update_rgb(now_ms);

    if (beep_timer_expired(&s_beep, now_ms) != 0)
    {
        bsp_beep_set(0);
        beep_timer_clear(&s_beep);
    }

    if ((loopn % 100u) == 50u) /* 每 1 s，与心跳(loopn%100==0)错开 */
    {
        integ_report_status();
    }
}
#endif /* LOCK_INTEG */
