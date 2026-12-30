/*
 * SIM-1 固件命令行模拟器主程序。
 *
 * 两种入口（docs/27 §8）：
 *   --test         自动跑 S1~S5 验收场景，逐项打印 PASS/FAIL，退出码 0=全过。
 *   --interactive  逐行命令交互（默认）：每行一条本机命令，标准输出每行一条 JSON。
 *
 * 复用真实固件 C：本文件只驱动 sim_core（进而调用 lock_integ_loop 与全部纯 C 裁决模块）。
 * 不开发网页、不烧录；所有输出为“固件模拟”，不直接写 unlock=true。
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "sim_core.h"
#include "fp_auth.h"     /* FP_AUTH_NONE/OK/FAIL */
#include "lock_auth.h"   /* LOCK_AUTH_STATE_* / LOCK_AUTH_METHOD_* */
#include "lock_integ.h"
#include "lock_access.h"
#include "lock_pin_policy.h"
#include "tts_catalog.h"
#include "rgb_indicator.h"

/* 演示卡 UID（与固件 lock_cred 白名单一致；仅用于本机演示，非密钥） */
static const uint8_t CARD_A[4] = { 0x93u, 0x6Au, 0x65u, 0x16u };
static const uint8_t CARD_B[4] = { 0x53u, 0x3Au, 0x58u, 0x16u };
static const uint8_t CARD_C[4] = { 0x43u, 0x1Fu, 0x64u, 0x16u };
static const uint8_t CARD_D[4] = { 0x43u, 0xC0u, 0x56u, 0x16u };
static const uint8_t CARD_X[4] = { 0x11u, 0x22u, 0x33u, 0x44u }; /* 陌生卡 */

/* ------------------------------------------------------------------ */
/* 断言与场景                                                          */
/* ------------------------------------------------------------------ */

static int g_pass = 0;
static int g_fail = 0;

static void chk(const char *name, int cond)
{
    if (cond) { g_pass++; fprintf(stderr, "  PASS %s\n", name); }
    else { g_fail++; fprintf(stderr, "  FAIL %s\n", name); }
}

static void scenario_s1(void)
{
    sim_snapshot_t s;

    fprintf(stderr, "== S1 启动至 READY，输入演示 PIN 再按 # ==\n");
    sim_reset();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S1 启动后无尝试/无开锁", (s.attempts == 0u) && (s.unlock_notify == 0u));

    sim_type_digits("123456");
    sim_press_hash();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S1 只产生一次开锁通知", s.unlock_notify == 1u);
    chk("S1 认证状态为已开锁", s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED);
    chk("S1 认证尝试恰 1 次", s.attempts == 1u);
    chk("S1 日志不含 PIN 明文", sim_uart_log_contains("123456") == 0);
    sim_print_status();
}

static void scenario_s2(void)
{
    sim_snapshot_t s;
    lock_auth_t a;
    uint32_t d;
    uint32_t now;

    fprintf(stderr, "== S2 5 s 授权窗口：4990/5000 ms 边界与不续期 ==\n");
    sim_reset();
    sim_flush_events();
    sim_type_digits("123456");
    sim_press_hash();
    sim_flush_events();
    sim_snapshot(&s);
    d = s.deadline_ms;
    chk("S2 首次授权成功", (s.unlock_notify == 1u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED));

    now = sim_now_ms();
    if (d >= 20u && (d - 20u) > now) { sim_advance_ms((d - 20u) - now); }
    sim_finger(FP_AUTH_OK);        /* 窗口内再认证（指纹命中），不续期 */
    sim_advance_ms(10u);           /* 恰好推进到 deadline-10（=4990 ms） */
    sim_flush_events();
    sim_snapshot(&s);
    chk("S2 4990ms 再认证不重复开锁", s.unlock_notify == 1u);
    chk("S2 窗口内重复指纹 UNLOCK 事件总数为 1", lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 1u);
    chk("S2 4990ms 截止时刻不续期", s.deadline_ms == d);
    chk("S2 4990ms 仍在已开锁窗口", s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED);

    sim_advance_ms(10u);           /* 推进到 deadline（=5000 ms） */
    sim_flush_events();
    sim_snapshot(&s);
    chk("S2 5000ms 到期回待机", s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE);
    chk("S2 全程只一次开锁", s.unlock_notify == 1u);
    chk("S2 回锁后 UNLOCK 事件仍仅一次", lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 1u);

    /* 单元测试：直接传毫秒，另查 4999 ms。 */
    lock_auth_init(&a, 1000u);
    (void)lock_auth_attempt(&a, LOCK_AUTH_METHOD_PIN, 1, 1000u); /* deadline=6000 */
    chk("S2 单测 4999ms 未回待机",
        (lock_auth_tick(&a, 5999u) == 0) && (lock_auth_state(&a) == LOCK_AUTH_STATE_UNLOCKED));
    chk("S2 单测 5000ms 回待机",
        (lock_auth_tick(&a, 6000u) == 1) && (lock_auth_state(&a) == LOCK_AUTH_STATE_IDLE));
    sim_print_status();
}

static void scenario_s3(void)
{
    sim_snapshot_t s;

    fprintf(stderr, "== S3 已登记卡持续贴住 / 移开再贴 / 陌生卡 ==\n");
    sim_reset();
    sim_flush_events();

    sim_card_present(CARD_A, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S3 已登记卡贴住开锁一次", (s.unlock_notify == 1u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED));

    sim_advance_ms(300u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S3 持续贴卡不重复触发", s.unlock_notify == 1u);

    sim_advance_ms(5000u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S3 授权到期回待机(仍贴卡)", (s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE) && (s.unlock_notify == 1u));

    sim_card_remove();
    sim_advance_ms(300u);
    sim_flush_events();
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S3 移开确认后再贴可再次开锁", s.unlock_notify == 2u);

    sim_card_remove();
    sim_advance_ms(300u);
    sim_advance_ms(5000u);         /* 让第二次窗口过期 */
    sim_flush_events();
    sim_card_present(CARD_X, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S3 陌生卡拒绝不授权",
        (s.unlock_notify == 2u) && (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED) && (s.fail_count >= 1u));
    sim_print_status();
}

static void scenario_s4(void)
{
    sim_snapshot_t s;
    uint32_t at;
    uint32_t un;

    fprintf(stderr, "== S4 指纹 无结果/未命中/命中 + 门磁变化 ==\n");
    sim_reset();
    sim_flush_events();

    sim_finger(FP_AUTH_NONE);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S4 指纹无结果不计错", (s.fail_count == 0u) && (s.attempts == 0u) && (s.unlock_notify == 0u));

    sim_finger(FP_AUTH_FAIL);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S4 指纹未命中计一次错", (s.fail_count == 1u) && (s.attempts == 1u));

    sim_finger(FP_AUTH_OK);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S4 指纹命中可开锁", (s.unlock_notify == 1u) &&
        (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED) && (s.fail_count == 0u));

    sim_advance_ms(5000u);         /* 让授权窗口过期 */
    sim_flush_events();
    sim_snapshot(&s);
    at = s.attempts;
    un = s.unlock_notify;

    sim_door_raw(1u);              /* 霍尔远 -> 关门（演示约定） */
    sim_advance_ms(60u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S4 门磁关门不授权", (s.unlock_notify == un) && (s.attempts == at) && (s.door == 1));

    sim_door_raw(0u);              /* 霍尔近 -> 开门（演示约定） */
    sim_advance_ms(60u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S4 门磁开门不授权", (s.unlock_notify == un) && (s.attempts == at) && (s.door == 0));
    sim_print_status();
}

static void scenario_s5(void)
{
    sim_snapshot_t s;
    uint32_t before;
    uint32_t d;
    uint32_t now;

    fprintf(stderr, "== S5 混合错误五次 -> 60 s 锁定 -> 到期恢复 ==\n");
    sim_reset();
    sim_flush_events();

    /* 第 1 次：PIN 错 */
    sim_type_digits("111111");
    sim_press_hash();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 第1次错(PIN)计错", (s.fail_count == 1u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_DENIED));
    sim_advance_ms(2200u);
    sim_flush_events();

    /* 第 2 次：陌生卡 */
    sim_card_present(CARD_X, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_card_remove();
    sim_advance_ms(300u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 第2次错(卡)计错", s.fail_count == 2u);
    sim_advance_ms(2200u);
    sim_flush_events();

    /* 第 3 次：指纹未命中 */
    sim_finger(FP_AUTH_FAIL);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 第3次错(指纹)计错", s.fail_count == 3u);
    sim_advance_ms(2200u);
    sim_flush_events();

    /* 第 4 次：PIN 错 */
    sim_type_digits("111111");
    sim_press_hash();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 第4次错(PIN)计错", s.fail_count == 4u);
    sim_advance_ms(2200u);
    sim_flush_events();

    /* 第 5 次：陌生卡 -> 进入 60 s 锁定 */
    sim_card_present(CARD_X, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_card_remove();
    sim_advance_ms(300u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 第5次错进入60s锁定", (s.fail_count == 5u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_LOCKOUT));
    chk("S5 进入锁定发出 04 告警事件脱敏行", sim_uart_log_contains("AL ev=LOCKOUT_ALARM") != 0);
    before = s.unlock_notify;
    d = s.deadline_ms;
    chk("S5 混合五错刚锁定 UNLOCK 事件为 0", lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u);

    /* 锁定期输入正确码：仍拒绝 */
    sim_type_digits("123456");
    sim_press_hash();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 锁定期正确码仍拒绝", (s.unlock_notify == before) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_LOCKOUT));

    /* 锁定期追加正确指纹与已登记卡：均不得产生 UNLOCK 事件、不额外扣 fail_count */
    sim_finger(FP_AUTH_OK);
    sim_advance_ms(20u);
    sim_flush_events();
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(180u);
    sim_flush_events();
    sim_card_remove();
    sim_advance_ms(80u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 锁定期正确指纹/卡/PIN 后开锁通知不变",
        (s.unlock_notify == before) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_LOCKOUT));
    chk("S5 锁定期间正确指纹/卡/PIN 的 UNLOCK 事件为 0",
        lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u);
    chk("S5 锁定期间失败计数仍为 5（不重复扣失败）", s.fail_count == 5u);

    /* 推进到到期前 10 ms，仍锁定；再 +10 ms 到期恢复 */
    now = sim_now_ms();
    if (d > (now + 10u)) { sim_advance_ms((d - 10u) - now); }
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 59.99s 仍锁定", s.auth_state == (uint32_t)LOCK_AUTH_STATE_LOCKOUT);
    sim_advance_ms(10u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 到期回待机并清空失败", (s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE) && (s.fail_count == 0u));
    chk("S5 到期未操作前仍无 UNLOCK 事件", lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u);

    /* 到期后首次合法操作新增且只新增一次 UNLOCK */
    sim_type_digits("123456");
    sim_press_hash();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 到期后正确码恢复开锁", (s.unlock_notify == before + 1u) &&
        (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED));
    chk("S5 到期后首次合法操作新增一次 UNLOCK 事件",
        lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 1u);
    sim_print_status();
}

/* ------------------------------------------------------------------ */
/* 整改回归（2026-12-26）：02/03/04 接入后的整机失败关闭与持久化       */
/* ------------------------------------------------------------------ */

static uint32_t g_test_rand_seq = 0u;

static int test_rand_fill(void *ctx, uint8_t *out, uint32_t len)
{
    uint32_t *seq = (uint32_t *)ctx;
    uint32_t i;

    if ((seq == NULL) || (out == NULL)) { return 0; }
    for (i = 0u; i < len; i++)
    {
        *seq += 1u;
        out[i] = (uint8_t)(((*seq) * 37u + 0x5Au + i * 11u) & 0xFFu);
    }
    return 1;
}

static const lock_pin_random_if_t g_test_random = { &g_test_rand_seq, test_rand_fill };

static void type_pin_hash(const char *digits)
{
    sim_type_digits(digits);
    sim_press_hash();
}

/* S6：撤销卡/指纹后整机拒绝（不只看归属查询）；落盘后重启仍生效；损坏快照 fail-closed。 */
static void scenario_s6_revoke_persist(void)
{
    sim_snapshot_t s;
    int rc;

    fprintf(stderr, "== S6 撤销生效/重启保持/落盘失败与损坏快照失败关闭 ==\n");
    sim_store_set_enabled(1);
    sim_store_fail_writes(0);
    sim_reset();
    sim_flush_events();

    chk("S6 持久化就绪且 CFG 脱敏行可观测",
        (lock_integ_store_ready() == 1) && sim_uart_log_contains("CFG acc_ok=1 pin_err=0 store=1") != 0);

    /* 未登记页 1 不得因指纹 OK 就放行（旧行为任意 OK 即通过）。 */
    sim_finger_page(FP_AUTH_OK, 1u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 未登记指纹页拒绝且计一次失败",
        (s.unlock_notify == 0u) && (s.fail_count == 1u) &&
        (s.attempts == 1u) && (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED));

    /* 等待拒绝态回待机后撤销已登记卡 A：删 02 权威记录 + 落盘。 */
    sim_advance_ms(2200u);
    sim_flush_events();
    rc = lock_integ_card_remove_uid(CARD_A, 4u);
    chk("S6 撤销卡 A 成功落盘", rc == (int)LOCK_ACCESS_OK);
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 已撤销卡 A 整机拒绝",
        (s.unlock_notify == 0u) && (s.fail_count == 2u) &&
        (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED) &&
        sim_uart_log_contains("IA m=R ok=0") != 0);
    sim_card_remove();
    sim_advance_ms(300u);

    /* 撤销指纹页 0：删 02 权威记录 + 落盘。 */
    sim_advance_ms(2200u);
    sim_flush_events();
    rc = lock_integ_fp_remove_page(0u);
    chk("S6 撤销指纹页 0 成功落盘", rc == (int)LOCK_ACCESS_OK);
    sim_finger_page(FP_AUTH_OK, 0u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 已撤销指纹页 0 整机拒绝",
        (s.unlock_notify == 0u) && (s.fail_count == 3u) &&
        (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED) &&
        sim_uart_log_contains("IA m=F ok=0") != 0);

    /* 冷重启（保留持久化快照）：撤销结果保持，其他演示凭据仍可用。 */
    sim_reboot();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 重启后计数归零并完成初始化", (s.attempts == 0u) && (s.unlock_notify == 0u));
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 重启后已撤销卡 A 仍拒绝",
        (s.unlock_notify == 0u) && (s.fail_count == 1u) &&
        (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED));
    sim_card_remove();
    sim_advance_ms(300u);
    sim_finger_page(FP_AUTH_OK, 0u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 重启后已撤销指纹页 0 仍拒绝", (s.unlock_notify == 0u) && (s.fail_count == 2u));

    sim_advance_ms(2200u);
    sim_flush_events();
    sim_card_present(CARD_B, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 重启后未撤销卡 B 仍可开锁",
        (s.unlock_notify == 1u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED));
    sim_card_remove();
    sim_advance_ms(300u);
    sim_flush_events();

    /* 损坏快照：init/策略恢复失败 → PIN fail-closed（SE 行、不增加密码失败计数）。 */
    sim_store_corrupt();
    sim_reboot();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 损坏快照导致初始化失败关闭",
        (lock_integ_store_ready() == 0) && (lock_integ_pin_load_failed() != 0) &&
        sim_uart_log_contains("CFG acc_ok=0 pin_err=1 store=0") != 0);
    type_pin_hash("123456");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S6 策略不可用时 PIN 拒绝且不计 lock_auth 失败",
        (s.unlock_notify == 0u) && (s.fail_count == 0u) &&
        (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED) &&
        sim_uart_log_contains("SE m=P") != 0 &&
        sim_uart_log_contains("IA m=P ok=0") != 0);
    sim_store_fail_writes(0);
}

/* S7：临时码签发需随机源+真实持久化；有限次先落盘再扣次；写失败不计失败；重启保持。 */
static void scenario_s7_temp_policy(void)
{
    sim_snapshot_t s;
    char ref[LOCK_ACCESS_TEMP_REF_LEN + 1u];
    char ref2[LOCK_ACCESS_TEMP_REF_LEN + 1u];
    char ref3[LOCK_ACCESS_TEMP_REF_LEN + 1u];
    int rc;
    uint32_t before;
    uint32_t fail_before;

    fprintf(stderr, "== S7 临时码签发/核销一次/写失败关闭/重启恢复/防窥持久化 ==\n");
    sim_store_set_enabled(1);
    sim_store_fail_writes(0);
    sim_reset();
    sim_flush_events();
    memset(ref, 0, sizeof(ref));
    memset(ref2, 0, sizeof(ref2));
    memset(ref3, 0, sizeof(ref3));

    lock_integ_bind_random(NULL);
    lock_integ_set_clock(1800000000u, 1u);
    rc = lock_integ_temp_add("654321", 1800000600u, 1u, ref, sizeof(ref));
    chk("S7 未绑定随机源拒绝签发临时码", rc == (int)LOCK_PIN_TEMP_ERR_RANDOM);

    lock_integ_bind_random(&g_test_random);
    rc = lock_integ_temp_add("12345", 1800000600u, 1u, ref, sizeof(ref));
    chk("S7 非法 5 位 PIN 拒绝", rc == (int)LOCK_PIN_TEMP_ERR_PARAM);
    rc = lock_integ_temp_add("654321", 1800000600u, 1u, ref, sizeof(ref));
    chk("S7 持久化就绪+随机源绑定可签发",
        (rc == 0) && (ref[0] == 't') && (strlen(ref) == 17u) &&
        (lock_integ_temp_count() == 1u));
    rc = lock_integ_temp_add("654321", 1800000600u, 1u, ref2, sizeof(ref2));
    chk("S7 重复临时码被拒", rc > 0);

    type_pin_hash("654321");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S7 临时码使用方法 T 授权开锁",
        (s.unlock_notify == 1u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED) &&
        (s.fail_count == 0u) && sim_uart_log_contains("IA m=T ok=1") != 0);
    chk("S7 有限次用完即删除", lock_integ_temp_count() == 0u);

    sim_advance_ms(5100u);
    sim_flush_events();
    type_pin_hash("654321");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S7 耗尽临时码再次提交拒绝",
        (s.unlock_notify == 1u) && (s.fail_count == 1u) &&
        (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED));

    /* 新增 2 次临时码，使用 1 次后冷重启：余量 1 应持久化。 */
    sim_advance_ms(2200u);
    sim_flush_events();
    rc = lock_integ_temp_add("777777", 1800000600u, 2u, ref2, sizeof(ref2));
    chk("S7 签发 2 次临时码成功", (rc == 0) && (lock_integ_temp_count() == 1u));
    type_pin_hash("777777");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S7 新临时码首次开锁", s.unlock_notify == 2u);

    sim_reboot();
    sim_flush_events();
    lock_integ_set_clock(1800000100u, 1u);
    chk("S7 重启后临时码余量保持（1 条）", lock_integ_temp_count() == 1u);
    type_pin_hash("777777");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S7 重启后临时码可再用一次", (s.unlock_notify == 1u) && (lock_integ_temp_count() == 0u));

    /* 写失败：有限次核销落盘失败 → 不解锁、不计密码失败、余量回滚；恢复后可再用。 */
    sim_advance_ms(5100u);
    sim_flush_events();
    rc = lock_integ_temp_add("888888", 1800000600u, 2u, ref3, sizeof(ref3));
    chk("S7 为写失败测试签发临时码", (rc == 0) && (lock_integ_temp_count() == 1u));
    sim_flush_events();
    sim_snapshot(&s);
    before = s.unlock_notify;
    fail_before = s.fail_count;
    sim_store_fail_writes(1);
    type_pin_hash("888888");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S7 核销落盘失败 fail-closed 且不计失败",
        (s.unlock_notify == before) && (s.fail_count == fail_before) &&
        (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED) &&
        sim_uart_log_contains("SE m=T") != 0 &&
        sim_uart_log_contains("IA m=T ok=0") != 0 &&
        (lock_integ_temp_count() == 1u));
    sim_store_fail_writes(0);
    type_pin_hash("888888");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S7 恢复写盘后同一临时码可授权", (s.unlock_notify == before + 1u) && (s.fail_count == 0u));

    rc = lock_integ_temp_del(ref3);
    chk("S7 管理删除临时码成功", (rc == 0) && (lock_integ_temp_count() == 0u));
    rc = lock_integ_temp_del(ref3);
    chk("S7 重复删除返回不存在", rc == (int)LOCK_PIN_TEMP_ERR_NOT_FOUND);

    rc = lock_integ_set_peek(1);
    chk("S7 防窥开启并落盘", (rc == 0) && (lock_integ_get_peek() == 1));
    sim_reboot();
    chk("S7 防窥设置重启后保持", lock_integ_get_peek() == 1);
    sim_flush_events();
}

/* S8：默认 NULL store 为演示路径（普通 PIN 可用；临时码/防窥不得报持久化成功）。 */
static void scenario_s8_demo_null_store(void)
{
    sim_snapshot_t s;
    char ref[LOCK_ACCESS_TEMP_REF_LEN + 1u];
    int rc;

    fprintf(stderr, "== S8 NULL store 演示路径：不报持久化成功，普通 PIN 保持可用 ==\n");
    sim_store_set_enabled(0);
    sim_store_fail_writes(0);
    sim_reset();
    sim_flush_events();

    chk("S8 演示路径 CFG 明确 store=0",
        (lock_integ_store_ready() == 0) &&
        sim_uart_log_contains("CFG acc_ok=1 pin_err=0 store=0") != 0);
    lock_integ_bind_random(&g_test_random);
    lock_integ_set_clock(1800000000u, 1u);
    memset(ref, 0, sizeof(ref));
    rc = lock_integ_temp_add("654321", 1800000600u, 1u, ref, sizeof(ref));
    chk("S8 NULL store 禁止签发临时码", rc == (int)LOCK_ACCESS_ERR_STORE);
    rc = lock_integ_set_peek(1);
    chk("S8 NULL store 防窥不报持久化成功", (rc == (int)LOCK_ACCESS_ERR_STORE) && (lock_integ_get_peek() == 0));

    type_pin_hash("123456");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S8 演示路径普通 PIN 仍可开锁",
        (s.unlock_notify == 1u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED) &&
        sim_uart_log_contains("IA m=P ok=1") != 0);

    sim_store_set_enabled(1);
    sim_flush_events();
}

/* S9：04 接入的本地时分/勿扰静音与门久开告警出口（只走 AL 行，不进 05 认证窗口）。 */
static void scenario_s9_alert_dnd(void)
{
    sim_snapshot_t s;
    int ev_before;
    int voice_ok;
    int voice_dnd;

    fprintf(stderr, "== S9 勿扰静音普通反馈 / 告警事件只走 AL 脱敏行 ==\n");
    sim_store_set_enabled(1);
    sim_store_fail_writes(0);
    sim_reset();
    sim_door_raw(1u);      /* 关门并等去抖稳定：门久开按新整机 5 s 阈值，准备阶段不得误触发 */
    sim_advance_ms(100u);
    sim_flush_events();

    /* 夜间 23:00 AUTO 勿扰：错误 PIN 仍拒绝并计数，但语音被静音（voice 保持 WELCOME=8）。 */
    lock_integ_set_local_time(1u, 23u, 0u);
    sim_flush_events();
    type_pin_hash("111111");
    sim_flush_events();
    sim_snapshot(&s);
    voice_dnd = s.last_voice;
    chk("S9 夜间错误 PIN 仍拒绝计错",
        (s.fail_count == 1u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_DENIED) &&
        (s.unlock_notify == 0u));
    chk("S9 夜间勿扰静音普通语音", voice_dnd == (int)TTS_ID_WELCOME);

    /* 日间 12:00：错误 PIN 提示语音恢复。 */
    sim_advance_ms(2200u);
    sim_flush_events();
    lock_integ_set_local_time(1u, 12u, 0u);
    type_pin_hash("111111");
    sim_flush_events();
    sim_snapshot(&s);
    voice_ok = s.last_voice;
    chk("S9 日间错误 PIN 恢复提示语音", voice_ok == (int)TTS_ID_DENIED);

    /* 门久开：整机阈值 5 s 首次产生 active，其后每 30 s 提醒不再分配事件号（docs/04 §4.2）。
     * 门久开以 ALERT 事件写入 05 窗口用于断网回放，但不得计为认证 UNLOCK/DENY（认证结果计数不变）。 */
    sim_advance_ms(2200u);
    sim_flush_events();
    ev_before = (int)lock_integ_event_count();
    sim_door_raw(0u);
    sim_advance_ms(4900u);  /* 未到 5 s：不产生告警 */
    sim_flush_events();
    chk("S9 开门不足 5 s 不产生门久开告警",
        (sim_uart_log_contains("AL ev=DOOR_LONG_RECORD") == 0) &&
        ((int)lock_integ_event_count() == ev_before));
    sim_advance_ms(200u);   /* 越过 5 s 阈值 */
    sim_flush_events();
    chk("S9 门久开告警走 AL 脱敏行",
        sim_uart_log_contains("AL ev=DOOR_LONG_RECORD") != 0);
    sim_advance_ms(30000u); /* 约第 35 s 再次提醒，但不再新增事件号 */
    sim_flush_events();
    chk("S9 门久开 30 s 提醒不重复建档",
        ((int)lock_integ_event_count() == ev_before + 1) &&
        (sim_uart_log_contains("AL ev=REMIND") != 0));
    {
        lock_event_t le;
        int added = (int)lock_integ_event_count() - ev_before;
        int is_active_alert = 0;

        memset(&le, 0, sizeof(le));
        if ((added >= 1) &&
            (lock_integ_event_peek_at(lock_integ_event_count() - 1u, &le) == 0))
        {
            is_active_alert = lock_event_is_door_long(&le) &&
                              (lock_event_door_long_recovered(&le) == 0);
        }
        chk("S9 门久开以 ALERT door_long active 写入 05 窗口（不计认证 UNLOCK/DENY）",
            (added == 1) && (is_active_alert != 0) &&
            (lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u));
    }
}

/* S10：05 事件与开锁裁决对账（通知入队失败、03 桥窗口忽略、只读 peek 对账）。 */
static void scenario_s10_event_reconcile(void)
{
    lock_event_t e;
    uint32_t i;
    uint32_t ok_seen = 0u;
    uint32_t n_before;
    uint32_t d_before;
    int rc_temp;
    char ref_temp[LOCK_ACCESS_TEMP_REF_LEN + 1u];

    fprintf(stderr, "== S10 事件与开锁裁决对账（通知失败 / 03 窗口忽略 / peek 只读） ==\n");

    /* A. 演示路径：notify 入队失败 → 不记 UNLOCK 成功事件 */
    sim_store_set_enabled(0);
    sim_reset();
    sim_fail_unlock_notify(1);
    type_pin_hash("123456");
    sim_advance_ms(300u);
    sim_flush_events();
    chk("S10 notify 返回 0 时不记 UNLOCK 事件",
        lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u);
    sim_fail_unlock_notify(0);

    /* B. 演示路径：解锁窗口内重复提交 PIN 被忽略 → 不写 OK 也不写 DENY */
    sim_reset();
    type_pin_hash("123456");
    sim_flush_events();
    chk("S10 首次 PIN 产生 1 次 UNLOCK 事件",
        lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 1u);
    sim_advance_ms(100u);
    sim_flush_events();
    n_before = lock_integ_event_count();
    d_before = lock_integ_event_result_count(LOCK_EVENT_RESULT_DENY);
    type_pin_hash("123456");
    sim_advance_ms(50u);
    sim_flush_events();
    chk("S10 演示路径窗口内重复 PIN 忽略且不写新事件",
        (lock_integ_event_count() == n_before) &&
        (lock_integ_event_result_count(LOCK_EVENT_RESULT_DENY) == d_before) &&
        (lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 1u));

    /* C. 持久路径（03 桥）：窗口内重复 PIN 返回 IGNORED_UNLOCKED → 不写事件；并用 peek 核对 OK 方法 */
    sim_store_set_enabled(1);
    sim_reset();
    type_pin_hash("123456");
    sim_flush_events();
    chk("S10 桥接路径首次 PIN 产生 1 次 UNLOCK 事件",
        lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 1u);
    sim_advance_ms(100u);
    sim_flush_events();
    n_before = lock_integ_event_count();
    d_before = lock_integ_event_result_count(LOCK_EVENT_RESULT_DENY);
    type_pin_hash("123456");
    sim_advance_ms(50u);
    sim_flush_events();
    chk("S10 03 桥 IGNORED_UNLOCKED 不新增 DENY/OK 事件",
        (lock_integ_event_count() == n_before) &&
        (lock_integ_event_result_count(LOCK_EVENT_RESULT_DENY) == d_before) &&
        (lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 1u));

    for (i = 0u; i < lock_integ_event_count(); i++)
    {
        if (lock_integ_event_peek_at(i, &e) == 0 && e.result == LOCK_EVENT_RESULT_OK)
        {
            ok_seen++;
            chk("S10 peek 出的 UNLOCK 事件方法为 PIN",
                (e.method == LOCK_EVENT_METHOD_PIN));
        }
    }
    chk("S10 peek 对账的 UNLOCK 总数与 result_count 一致",
        ok_seen == lock_integ_event_result_count(LOCK_EVENT_RESULT_OK));

    /* ---- 以下为通知入队失败（rtos_app_notify_unlock 返回 0）后的状态一致性回归 ---- */
    /* D. 演示路径 PIN：成功计数/状态/RGB/语音/5s 窗口/fail_count 全部一致 */
    sim_store_set_enabled(0);
    sim_reset();
    sim_flush_events();
    sim_fail_unlock_notify(1);
    type_pin_hash("123456");
    sim_advance_ms(300u);
    sim_flush_events();
    {
        sim_snapshot_t s;
        sim_snapshot(&s);
        chk("S10-D 通知失败不计成功计数且实际未通知", (s.ok == 0u) && (s.unlock_notify == 0u));
        chk("S10-D 通知失败不进入 UNLOCKED 态", s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE);
        chk("S10-D 通知失败无残留 5 秒窗口", s.deadline_ms == 0u);
        chk("S10-D 通知失败 RGB 不显示绿色", (s.rgb_bits & (uint8_t)RGB_COLOR_GREEN) == 0u);
        chk("S10-D 通知失败不播开锁成功语音与蜂鸣",
            (s.last_voice != (int)TTS_ID_UNLOCKED) && (s.beep_on == 0u));
        chk("S10-D 内部通知失败不计密码错误", s.fail_count == 0u);
    }
    chk("S10-D 通知失败窗口无 OK 事件且记 DENY",
        (lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u) &&
        (lock_integ_event_result_count(LOCK_EVENT_RESULT_DENY) == 1u));

    /* 连续共 5 次通知失败：不得因内部故障累满 5 次进入 60 s LOCKOUT */
    for (i = 0u; i < 4u; i++)
    {
        type_pin_hash("123456");
        sim_advance_ms(300u);
        sim_flush_events();
    }
    {
        sim_snapshot_t s;
        sim_snapshot(&s);
        chk("S10-D 连续 5 次通知失败仍不进入 LOCKOUT",
            (s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE) && (s.fail_count == 0u) &&
            (s.ok == 0u) && (s.unlock_notify == 0u));
    }

    /* 恢复通知后首次正确 PIN 正常开锁（回滚未污染后续裁决） */
    sim_fail_unlock_notify(0);
    type_pin_hash("123456");
    sim_advance_ms(50u);
    sim_flush_events();
    {
        sim_snapshot_t s;
        sim_snapshot(&s);
        chk("S10-D 通知恢复后正确 PIN 正常开锁",
            (s.unlock_notify == 1u) && (s.ok == 1u) &&
            (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED) && (s.fail_count == 0u));
    }

    /* E. 指纹与已登记卡在通知失败下同样不显示授权/成功反馈 */
    sim_store_set_enabled(0);
    sim_reset();
    sim_fail_unlock_notify(1);
    sim_finger(FP_AUTH_OK);
    sim_advance_ms(150u);
    sim_flush_events();
    {
        sim_snapshot_t s;
        sim_snapshot(&s);
        chk("S10-E 指纹通知失败无状态/计数/RGB/语音残留",
            (s.unlock_notify == 0u) && (s.ok == 0u) &&
            (s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE) && (s.deadline_ms == 0u) &&
            ((s.rgb_bits & (uint8_t)RGB_COLOR_GREEN) == 0u) &&
            (s.last_voice != (int)TTS_ID_UNLOCKED) && (s.fail_count == 0u));
    }
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(150u);
    sim_flush_events();
    {
        sim_snapshot_t s;
        sim_snapshot(&s);
        chk("S10-E 已登记卡通知失败无状态/计数/RGB/语音残留",
            (s.unlock_notify == 0u) && (s.ok == 0u) &&
            (s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE) && (s.deadline_ms == 0u) &&
            ((s.rgb_bits & (uint8_t)RGB_COLOR_GREEN) == 0u) &&
            (s.last_voice != (int)TTS_ID_UNLOCKED) && (s.fail_count == 0u));
    }
    sim_card_remove();
    sim_fail_unlock_notify(0);
    sim_advance_ms(300u);
    sim_flush_events();

    /* F. 临时码通知失败：已核销权限不回补、冷重启后仍保持已消费（防止权限重放） */
    sim_store_set_enabled(1);
    sim_store_fail_writes(0);
    sim_reset();
    sim_flush_events();
    lock_integ_bind_random(NULL);
    lock_integ_set_clock(1800000000u, 1u);
    lock_integ_bind_random(&g_test_random);
    rc_temp = lock_integ_temp_add("654321", 1800000600u, 1u, ref_temp, sizeof(ref_temp));
    chk("S10-F 签发一次性临时码成功", (rc_temp == 0) && (lock_integ_temp_count() == 1u));

    sim_fail_unlock_notify(1);
    type_pin_hash("654321");
    sim_advance_ms(300u);
    sim_flush_events();
    {
        sim_snapshot_t s;
        sim_snapshot(&s);
        chk("S10-F 临时码通知失败不开门且不计密码错误",
            (s.unlock_notify == 0u) && (s.ok == 0u) &&
            (s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE) && (s.deadline_ms == 0u) &&
            ((s.rgb_bits & (uint8_t)RGB_COLOR_GREEN) == 0u) &&
            (s.last_voice != (int)TTS_ID_UNLOCKED) && (s.fail_count == 0u));
    }
    chk("S10-F 临时码通知失败后已核销不回补", lock_integ_temp_count() == 0u);
    chk("S10-F 临时码通知失败不记 UNLOCK 事件",
        lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u);

    sim_fail_unlock_notify(0);
    sim_reboot(); /* 冷重启验证落盘快照也是已消费态（sim_reboot 会清通知失败注入） */
    sim_flush_events();
    type_pin_hash("654321");
    sim_advance_ms(300u);
    sim_flush_events();
    {
        sim_snapshot_t s;
        sim_snapshot(&s);
        chk("S10-F 重启恢复通知后同一临时码不可重放开门",
            (s.unlock_notify == 0u) && (s.auth_state != (uint32_t)LOCK_AUTH_STATE_UNLOCKED) &&
            (lock_integ_temp_count() == 0u));
    }

    lock_integ_bind_random(NULL);
    sim_store_set_enabled(1);
}

/* S11：刷卡事件真实 UID 保真（4/7/10 字节、前导零、人员归属）与拒绝/锁定/通知失败零泄露。 */
static const uint8_t CARD_LEAD4[4]  = { 0x00u, 0xA5u, 0x00u, 0x5Bu };
static const uint8_t CARD_UID7[7]   = { 0x04u, 0x8Au, 0x2Bu, 0xC1u, 0xD2u, 0xE3u, 0x00u };
static const uint8_t CARD_UID10[10] = { 0x00u, 0x1Bu, 0x2Cu, 0x3Du, 0x4Eu,
                                        0x5Fu, 0x60u, 0x71u, 0x82u, 0x93u };

static int event_uid_not_equal(const lock_event_t *e, const uint8_t *uid, uint8_t len)
{
    return (memcmp(e->uid, uid, len) != 0) ? 1 : 0;
}

static void scenario_s11_rfid_uid_record(void)
{
    lock_event_t e;
    lock_event_window_t w_local;
    sim_snapshot_t s;
    char json[256];
    uint32_t n;

    fprintf(stderr, "== S11 刷卡事件真实 UID（4/7/10 字节/前导零/归属）与零泄露回归 ==\n");
    sim_store_set_enabled(1); /* 管理登记须有 SIM 持久后端 */

    /* A. 前导零 4 字节卡 + 非零人员归属 + 持续贴卡抑制 + 移开再贴 */
    sim_reset();
    sim_door_raw(1u);      /* 关门并等去抖稳定：本组只核对刷卡事件，避免 5 s 门久开告警混入计数 */
    sim_advance_ms(100u);
    sim_flush_events();
    chk("S11-A 建人员 4242 成功", lock_integ_user_add_with_id(4242u, "User4242") == 0);
    chk("S11-A 登记前导零 4 字节卡成功", lock_integ_card_add_uid(CARD_LEAD4, 4u, 4242u) == 0);
    sim_card_present(CARD_LEAD4, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    n = lock_integ_event_count();
    memset(&e, 0, sizeof(e));
    chk("S11-A 前导零卡产生 1 条窗口事件", (n == 1u) && (lock_integ_event_peek_at(0u, &e) == 0));
    chk("S11-A R 成功事件 uid_len=4 且逐字节含前导零相等",
        (e.method == LOCK_EVENT_METHOD_CARD) && (e.result == LOCK_EVENT_RESULT_OK) &&
        (e.uid_len == 4u) && (memcmp(e.uid, CARD_LEAD4, 4u) == 0));
    chk("S11-A 人员归属 person_id=4242 且时间可信标志保留为 0",
        (e.person_id == 4242u) && (e.time_trusted == 0u));
    chk("S11-A 正常写事件零异常（g_integ_ev_err=0）",
        (g_integ_ev_err == 0u) && (sim_uart_log_contains("EVW ") == 0));

    sim_advance_ms(5200u); /* 卡不拿开，超过 5 s 窗口 */
    sim_flush_events();
    sim_snapshot(&s);
    chk("S11-A 持续贴卡越过 5 s 不重复授权也不新增事件",
        (lock_integ_event_count() == 1u) && (s.unlock_notify == 1u) &&
        (s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE));
    sim_card_remove();
    sim_advance_ms(400u);
    sim_card_present(CARD_LEAD4, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    n = lock_integ_event_count();
    memset(&e, 0, sizeof(e));
    (void)lock_integ_event_peek_at(1u, &e);
    chk("S11-A 移开再贴且窗口已过：新增第 2 条真实 UID 事件",
        (n == 2u) && (e.id == 2u) && (e.result == LOCK_EVENT_RESULT_OK) &&
        (e.uid_len == 4u) && (memcmp(e.uid, CARD_LEAD4, 4u) == 0));
    sim_card_remove();
    sim_advance_ms(400u);

    /* B. 7 字节与 10 字节卡端到端（integ_rfid → integ_attempt → 事件窗口） */
    sim_reset();
    sim_door_raw(1u);      /* 关门并等去抖稳定：跨 5 s 授权窗时避免门久开告警混入事件索引 */
    sim_advance_ms(100u);
    sim_flush_events();
    (void)lock_integ_user_add_with_id(4242u, "User4242");
    chk("S11-B 登记 7 字节卡成功", lock_integ_card_add_uid(CARD_UID7, 7u, 4242u) == 0);
    chk("S11-B 登记 10 字节卡成功", lock_integ_card_add_uid(CARD_UID10, 10u, 4242u) == 0);
    sim_card_present(CARD_UID7, 7u);
    sim_advance_ms(120u);
    sim_card_remove();
    sim_advance_ms(5300u); /* 移卡并跨过 5 s 授权窗口 */
    sim_card_present(CARD_UID10, 10u);
    sim_advance_ms(120u);
    sim_flush_events();
    n = lock_integ_event_count();
    memset(&e, 0, sizeof(e));
    (void)lock_integ_event_peek_at(0u, &e);
    chk("S11-B 7 字节卡 UNLOCK 保留完整 7 字节与末尾 00",
        (n == 2u) && (e.result == LOCK_EVENT_RESULT_OK) && (e.uid_len == 7u) &&
        (memcmp(e.uid, CARD_UID7, 7u) == 0) && (e.person_id == 4242u));
    memset(&e, 0, sizeof(e));
    (void)lock_integ_event_peek_at(1u, &e);
    chk("S11-B 10 字节卡 UNLOCK 保留前导 00 与完整 10 字节（未截成 4 字节）",
        (e.result == LOCK_EVENT_RESULT_OK) && (e.uid_len == 10u) &&
        (memcmp(e.uid, CARD_UID10, 10u) == 0) && (e.person_id == 4242u));
    chk("S11-B 长卡全程写事件零失败", g_integ_ev_err == 0u);

    /* C. 陌生卡拒绝不暴露卡号（C 窗口内部与格式化 JSON 均不含输入 UID） */
    sim_reset();
    sim_flush_events();
    sim_card_present(CARD_X, 4u);
    sim_advance_ms(120u);
    sim_card_remove();
    sim_advance_ms(300u);
    sim_flush_events();
    memset(&e, 0, sizeof(e));
    n = lock_integ_event_count();
    if ((n >= 1u) && (lock_integ_event_peek_at(n - 1u, &e) == 0) &&
        (lock_event_window_format_event(&e, json, sizeof(json)) > 0))
    {
        chk("S11-C 陌生卡只记 DENY 无 UNLOCK 且窗口 uid 非陌生卡号",
            (e.method == LOCK_EVENT_METHOD_CARD) && (e.result == LOCK_EVENT_RESULT_DENY) &&
            (lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u) &&
            (event_uid_not_equal(&e, CARD_X, 4u) != 0) && (strstr(json, "11223344") == NULL));
    }
    else
    {
        chk("S11-C 陌生卡只记 DENY 无 UNLOCK 且窗口 uid 非陌生卡号", 0);
    }

    /* D. 通知失败与锁定期：已登记卡均不暴露卡号、不记 OK、不增成功计数 */
    sim_reset();
    sim_flush_events();
    chk("S11-D 预登记 user 4242 与 10 字节卡成功",
        (lock_integ_user_add_with_id(4242u, "User4242") == 0) &&
        (lock_integ_card_add_uid(CARD_UID10, 10u, 4242u) == 0));
    sim_fail_unlock_notify(1);
    sim_card_present(CARD_UID10, 10u);
    sim_advance_ms(120u);
    sim_card_remove();
    sim_advance_ms(300u);
    sim_fail_unlock_notify(0);
    sim_flush_events();
    sim_snapshot(&s);
    memset(&e, 0, sizeof(e));
    n = lock_integ_event_count();
    if ((n >= 1u) && (lock_integ_event_peek_at(n - 1u, &e) == 0) &&
        (lock_event_window_format_event(&e, json, sizeof(json)) > 0))
    {
        chk("S11-D 已登记长卡通知失败：状态回滚且记 DENY 不暴露卡号",
            (s.ok == 0u) && (s.unlock_notify == 0u) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE) &&
            (e.result == LOCK_EVENT_RESULT_DENY) &&
            (event_uid_not_equal(&e, CARD_UID10, 10u) != 0) &&
            (strstr(json, "001B2C3D4E5F60718293") == NULL) && (g_integ_ev_err == 0u));
    }
    else
    {
        chk("S11-D 已登记长卡通知失败：状态回滚且记 DENY 不暴露卡号", 0);
    }

    sim_reset();
    sim_flush_events();
    {
        uint8_t i;
        for (i = 0u; i < 5u; i++)
        {
            type_pin_hash("000000");
            sim_advance_ms(2100u);
            sim_flush_events();
        }
    }
    sim_card_present(CARD_A, 4u); /* 锁定期内已登记正确卡 */
    sim_advance_ms(120u);
    sim_card_remove();
    sim_advance_ms(200u);
    sim_flush_events();
    n = lock_integ_event_count();
    {
        int found_deny_r_no_uid = 0;
        uint32_t idx;
        for (idx = 0u; idx < n; idx++)
        {
            if ((lock_integ_event_peek_at(idx, &e) == 0) &&
                (e.method == LOCK_EVENT_METHOD_CARD) && (e.result == LOCK_EVENT_RESULT_DENY) &&
                (event_uid_not_equal(&e, CARD_A, 4u) != 0))
            {
                found_deny_r_no_uid = 1;
            }
        }
        chk("S11-D 锁定期内已登记正确卡记 DENY 且不含卡号、UNLOCK 总数为 0",
            (found_deny_r_no_uid != 0) && (lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 0u));
    }

    /* E. 解锁窗口内刷卡不续期、不新增事件；record_uid 非法长度返回值契约 */
    sim_reset();
    sim_flush_events();
    type_pin_hash("123456");
    sim_advance_ms(100u);
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S11-E 5 s 窗口内刷已登记卡不新增 UNLOCK 事件也不误记 DENY",
        (lock_integ_event_count() == 1u) && (lock_integ_event_result_count(LOCK_EVENT_RESULT_OK) == 1u) &&
        (s.unlock_notify == 1u) && (s.ok == 1u));
    sim_card_remove();

    lock_event_window_init(&w_local);
    chk("S11-E record_uid 拒绝非 4/7/10 长度（返回 0 且不推进事件号高水位）",
        (lock_event_window_record_uid(&w_local, 100u, LOCK_EVENT_METHOD_CARD, 4242u,
                                      CARD_UID7, 6u, LOCK_EVENT_RESULT_OK, 0u) == 0u) &&
        (w_local.last_id == 0u) && (lock_event_window_count(&w_local) == 0u));
    chk("S11-E 本场景写事件零异常", g_integ_ev_err == 0u);
}

/* S12：v0.3.x/L2 管理入口（授权守卫、改密、登记卡、双采录指纹、指定删除、用户解绑区分）。 */
static const uint8_t CARD_U[4] = { 0xA1u, 0xB2u, 0xC3u, 0xD4u };

static void s12_wait_idle(uint32_t ms)
{
    sim_advance_ms(ms);
    sim_flush_events();
}

static void scenario_s12_admin_management(void)
{
    const uint32_t SESS = 0x5A17u;
    sim_snapshot_t s;
    lock_integ_admin_status_t st;
    uint32_t before;

    fprintf(stderr, "== S12 L2 管理入口：授权守卫/改密/登记卡/双采录指纹/指定删除/用户解绑 ==\n");
    sim_store_set_enabled(1);
    sim_store_fail_writes(0);
    sim_reset();
    sim_flush_events();

    /* 1. 未绑定守卫：全部管理入口拒绝（无按键/串口后门、无默认口令）。 */
    chk("S12-1 未绑定守卫改密被拒", lock_integ_admin_pin_set(SESS, "012345", 0u) == (int)LOCK_ACCESS_ERR_AUTH);
    chk("S12-1 未绑定守卫登记卡被拒", lock_integ_admin_card_enroll_begin(SESS, 0u, 1000u) == (int)LOCK_ACCESS_ERR_AUTH);
    chk("S12-1 未绑定守卫录指纹被拒", lock_integ_admin_fp_enroll_begin(SESS, 0u, 1000u) == (int)LOCK_ACCESS_ERR_AUTH);
    chk("S12-1 未绑定守卫删指纹被拒", lock_integ_admin_fp_delete_begin(SESS, 0u, 1000u) == (int)LOCK_ACCESS_ERR_AUTH);
    chk("S12-1 未绑定守卫解绑用户被拒", lock_integ_admin_user_unbind(SESS, 1u) == (int)LOCK_ACCESS_ERR_AUTH);
    chk("S12-1 未绑定守卫撤销卡被拒", lock_integ_admin_card_revoke(SESS, CARD_U, 4u) == (int)LOCK_ACCESS_ERR_AUTH);

    /* 2. 绑定替身守卫：错误会话/缺少操作权限均拒绝；正确会话放行。 */
    sim_admin_bind_stub_mask(SESS, 0x7Eu & ~(1u << LOCK_INTEG_ADMIN_OP_PIN_SET));
    chk("S12-2 守卫拒绝无 PIN_SET 权限的改密",
        lock_integ_admin_pin_set(SESS, "012345", 0u) == (int)LOCK_ACCESS_ERR_AUTH);
    chk("S12-2 守卫允许已授权操作（建卡登记受理）",
        lock_integ_admin_card_enroll_begin(SESS, 0u, 500u) == 0);
    lock_integ_admin_cancel();
    sim_advance_ms(20u);
    sim_flush_events();
    sim_admin_bind_stub(SESS);
    chk("S12-2 错误会话改密被拒", lock_integ_admin_pin_set(SESS + 1u, "012345", 0u) == (int)LOCK_ACCESS_ERR_AUTH);

    /* 3. 建测试人员 + 改密：前导零保留、旧码失效、新码生效、日志无明码、重启保持。 */
    chk("S12-3 建测试人员 5001", lock_integ_user_add_with_id(5001u, "L2User") == 0);
    before = 0u;
    sim_snapshot(&s);
    before = s.unlock_notify;
    type_pin_hash("123456");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-3 改密前旧密码 123456 可开锁", s.unlock_notify == before + 1u);
    s12_wait_idle(5200u);

    chk("S12-3 共享密码拒绝绑定人员",
        lock_integ_admin_pin_set(SESS, "012345", 5001u) == (int)LOCK_ACCESS_ERR_CONFLICT);
    chk("S12-3 授权改密为 012345（前导零）成功",
        lock_integ_admin_pin_set(SESS, "012345", 0u) == 0);
    chk("S12-3 改密日志不含 PIN 明码",
        (sim_uart_log_contains("012345") == 0) && (sim_uart_log_contains("123456") == 0));
    chk("S12-3 改密结果行脱敏 MG op=1 rc=0", sim_uart_log_contains("MG op=1 rc=0") != 0);

    sim_snapshot(&s);
    before = s.unlock_notify;
    type_pin_hash("123456");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-3 改密后旧密码失效", s.unlock_notify == before);
    s12_wait_idle(2200u);

    type_pin_hash("012345");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-3 改密后新密码 012345 生效且无人员归属",
        (s.unlock_notify == before + 1u) && (lock_integ_last_person() == 0u));
    s12_wait_idle(5200u);

    /* 写盘失败：新码不生效、旧码保持（内存回滚）。 */
    sim_store_fail_writes(1);
    chk("S12-3 改密写盘失败返回 ERR_STORE",
        lock_integ_admin_pin_set(SESS, "999999", 0u) == (int)LOCK_ACCESS_ERR_STORE);
    sim_store_fail_writes(0);
    type_pin_hash("999999");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-3 写盘失败的新码不可用", s.unlock_notify == before + 1u);
    s12_wait_idle(2200u);
    type_pin_hash("012345");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-3 写盘失败后旧码 012345 仍有效", s.unlock_notify == before + 2u);
    s12_wait_idle(5200u);

    sim_reboot();
    sim_flush_events();
    type_pin_hash("123456");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-3 重启后旧密码仍失效", s.unlock_notify == 0u);
    s12_wait_idle(2200u);
    type_pin_hash("012345");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-3 重启后新密码生效且仍无人员归属",
        (s.unlock_notify == 1u) && (lock_integ_last_person() == 0u));
    s12_wait_idle(5200u);

    /* 4. 从读卡器登记一张卡：登记期间不触发开锁；成功后可认证；重复/取消/超时/写失败不报成功。 */
    sim_admin_bind_stub(SESS);
    chk("S12-4 登记卡受理", lock_integ_admin_card_enroll_begin(SESS, 5001u, 2000u) == 0);
    lock_integ_admin_status(&st);
    chk("S12-4 登记卡进入等待贴卡", (st.active == 1u) && (st.stage == 1u));
    sim_snapshot(&s);
    before = s.unlock_notify;
    {
        uint32_t attempts_before = s.attempts;
        sim_card_present(CARD_U, 4u);
        sim_advance_ms(120u);
        sim_flush_events();
        lock_integ_admin_status(&st);
        sim_snapshot(&s);
        chk("S12-4 贴卡登记成功且期间不开锁不记认证",
            (st.active == 0u) && (st.last_rc == 0) && (s.unlock_notify == before) &&
            (s.attempts == attempts_before));
    }
    sim_card_remove();
    s12_wait_idle(300u);
    sim_card_present(CARD_U, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-4 新登记卡可开锁且归属 5001",
        (s.unlock_notify == before + 1u) && (lock_integ_last_person() == 5001u));
    s12_wait_idle(5200u);
    sim_card_remove();
    s12_wait_idle(300u);

    chk("S12-4 重复登记同一张卡受理", lock_integ_admin_card_enroll_begin(SESS, 5001u, 1000u) == 0);
    sim_card_present(CARD_U, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    lock_integ_admin_status(&st);
    chk("S12-4 重复卡返回 CONFLICT 不虚报成功", (st.active == 0u) && (st.last_rc == (int)LOCK_ACCESS_ERR_CONFLICT));
    sim_card_remove();
    s12_wait_idle(300u);

    chk("S12-4 取消登记受理", lock_integ_admin_card_enroll_begin(SESS, 0u, 5000u) == 0);
    s12_wait_idle(100u);
    lock_integ_admin_cancel();
    lock_integ_admin_status(&st);
    chk("S12-4 取消登记返回 CANCELLED 且未新增卡",
        (st.active == 0u) && (st.last_rc == (int)LOCK_INTEG_ADMIN_ERR_CANCELLED));
    chk("S12-4 超时未贴卡返回 TIMEOUT",
        (lock_integ_admin_card_enroll_begin(SESS, 0u, 200u) == 0));
    s12_wait_idle(400u);
    lock_integ_admin_status(&st);
    chk("S12-4 登记超时终态 TIMEOUT", (st.active == 0u) && (st.last_rc == (int)LOCK_INTEG_ADMIN_ERR_TIMEOUT));

    sim_store_fail_writes(1);
    chk("S12-4 写失败登记受理", lock_integ_admin_card_enroll_begin(SESS, 0u, 1000u) == 0);
    sim_card_present(CARD_UID7, 7u);
    sim_advance_ms(120u);
    sim_flush_events();
    lock_integ_admin_status(&st);
    chk("S12-4 登记写盘失败返回 ERR_STORE", (st.active == 0u) && (st.last_rc == (int)LOCK_ACCESS_ERR_STORE));
    sim_store_fail_writes(0);
    sim_card_remove();
    s12_wait_idle(300u);
    sim_card_present(CARD_UID7, 7u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-4 写盘失败的卡未生效（拒绝）", s.unlock_notify == before + 1u);
    s12_wait_idle(2200u);
    sim_card_remove();
    s12_wait_idle(300u);

    /* 5. 双采录一枚指纹：先选空闲页（跳过模块/02 已占用），成功后绑定；取消/超时/模块失败/写失败不报成功。 */
    chk("S12-5 录指纹受理", lock_integ_admin_fp_enroll_begin(SESS, 5001u, 2000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-5 双采录入成功并选空闲页 1",
        (st.active == 0u) && (st.last_rc == 0) && (st.last_page == 1u) &&
        (sim_fp_module_is_used(1u) == 1));
    sim_finger_page(FP_AUTH_OK, 1u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-5 新录指纹页 1 可开锁且归属 5001",
        (s.unlock_notify == before + 2u) && (lock_integ_last_person() == 5001u));
    s12_wait_idle(5200u);

    sim_fp_module_set_used(2u, 1); /* 模拟模块内页 2 有模板（02 无记录），录入须跳过 */
    chk("S12-5 再次录指纹受理", lock_integ_admin_fp_enroll_begin(SESS, 5001u, 2000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-5 跳过模块占用页 2 选页 3", (st.last_rc == 0) && (st.last_page == 3u) &&
        (sim_fp_module_is_used(3u) == 1));
    sim_finger_page(FP_AUTH_OK, 3u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-5 页 3 可开锁", s.unlock_notify == before + 3u);
    s12_wait_idle(5200u);

    sim_fp_admin_set_delay(5000u);
    chk("S12-5 取消录指纹受理", lock_integ_admin_fp_enroll_begin(SESS, 0u, 5000u) == 0);
    s12_wait_idle(100u);
    lock_integ_admin_cancel();
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-5 取消录指纹返回 CANCELLED 且未占用页 4",
        (st.active == 0u) && (st.last_rc == (int)LOCK_INTEG_ADMIN_ERR_CANCELLED) &&
        (sim_fp_module_is_used(4u) == 0));
    chk("S12-5 超时录指纹受理", lock_integ_admin_fp_enroll_begin(SESS, 0u, 200u) == 0);
    s12_wait_idle(300u);
    lock_integ_admin_status(&st);
    chk("S12-5 录指纹超时返回 TIMEOUT", (st.active == 0u) && (st.last_rc == (int)LOCK_INTEG_ADMIN_ERR_TIMEOUT));
    sim_fp_admin_set_delay(0u);

    sim_fp_admin_set_mode(1);
    chk("S12-5 模块失败录指纹受理", lock_integ_admin_fp_enroll_begin(SESS, 0u, 1000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-5 模块失败返回 ERR_MODULE", (st.active == 0u) && (st.last_rc == (int)LOCK_INTEG_ADMIN_ERR_MODULE));
    sim_fp_admin_set_mode(0);

    sim_store_fail_writes(1);
    chk("S12-5 写失败录指纹受理", lock_integ_admin_fp_enroll_begin(SESS, 0u, 1000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-5 录指纹写盘失败返回 ERR_STORE 且权限未生效",
        (st.active == 0u) && (st.last_rc == (int)LOCK_ACCESS_ERR_STORE) && (st.last_page == 4u));
    sim_store_fail_writes(0);
    sim_snapshot(&s);
    before = s.unlock_notify;
    sim_finger_page(FP_AUTH_OK, 4u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-5 写失败后的孤立模板无权限（拒绝）", s.unlock_notify == before);
    s12_wait_idle(2200u);

    /* 6. 指定删除指纹模板：模块模板与 02 权限都删除，其他页保留；失败不报成功。 */
    chk("S12-6 删除不存在的指纹页立即返回 NOTFOUND",
        lock_integ_admin_fp_delete_begin(SESS, 99u, 1000u) == (int)LOCK_ACCESS_ERR_NOTFOUND);
    chk("S12-6 指定删除页 1 受理", lock_integ_admin_fp_delete_begin(SESS, 1u, 2000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-6 删除页 1 成功：模块释放+02 移除",
        (st.active == 0u) && (st.last_rc == 0) && (st.last_page == 1u) &&
        (sim_fp_module_is_used(1u) == 0));
    sim_snapshot(&s);
    before = s.unlock_notify;
    sim_finger_page(FP_AUTH_OK, 1u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-6 已删指纹页 1 拒绝", s.unlock_notify == before);
    s12_wait_idle(2200u);
    sim_finger_page(FP_AUTH_OK, 3u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-6 删除页 1 保留其他页 3 可用", s.unlock_notify == before + 1u);
    s12_wait_idle(5200u);

    sim_fp_admin_set_mode(1);
    chk("S12-6 模块删除失败受理", lock_integ_admin_fp_delete_begin(SESS, 3u, 1000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-6 模块删除失败返回 ERR_MODULE 且不虚报成功",
        (st.active == 0u) && (st.last_rc == (int)LOCK_INTEG_ADMIN_ERR_MODULE) &&
        (sim_fp_module_is_used(3u) == 1));
    sim_fp_admin_set_mode(0);

    sim_store_fail_writes(1);
    chk("S12-6 删除写盘失败受理", lock_integ_admin_fp_delete_begin(SESS, 3u, 1000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-6 删除写盘失败返回 ERR_STORE（权限记录回滚保留）",
        (st.active == 0u) && (st.last_rc == (int)LOCK_ACCESS_ERR_STORE));
    sim_store_fail_writes(0);
    chk("S12-6 写失败回滚后 02 页 3 记录仍在（删除入口受理再取消）",
        lock_integ_admin_fp_delete_begin(SESS, 3u, 1000u) == 0);
    lock_integ_admin_cancel();
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-6 回滚后取消删除返回 CANCELLED", st.last_rc == (int)LOCK_INTEG_ADMIN_ERR_CANCELLED);

    /* 7. 用户解绑 ≠ 撤销卡权限 ≠ 删除指纹模板。 */
    chk("S12-7 建对照人员 6001", lock_integ_user_add_with_id(6001u, "UnbindUser") == 0);
    chk("S12-7 为 6001 登记卡受理", lock_integ_admin_card_enroll_begin(SESS, 6001u, 1000u) == 0);
    sim_card_present(CARD_UID10, 10u);
    sim_advance_ms(120u);
    sim_flush_events();
    lock_integ_admin_status(&st);
    chk("S12-7 为 6001 登记 10 字节卡成功", (st.active == 0u) && (st.last_rc == 0));
    sim_card_remove();
    s12_wait_idle(300u);
    chk("S12-7 为 6001 录指纹受理", lock_integ_admin_fp_enroll_begin(SESS, 6001u, 1000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-7 为 6001 录入指纹成功（页 1）", (st.last_rc == 0) && (st.last_page == 1u));

    chk("S12-7 用户解绑 6001 成功", lock_integ_admin_user_unbind(SESS, 6001u) == 0);
    sim_snapshot(&s);
    before = s.unlock_notify;
    sim_card_present(CARD_UID10, 10u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-7 解绑后卡本体保留仍可开锁但归属清空",
        (s.unlock_notify == before + 1u) && (lock_integ_last_person() == 0u));
    s12_wait_idle(5200u);
    sim_card_remove();
    s12_wait_idle(300u);
    sim_finger_page(FP_AUTH_OK, 1u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-7 解绑后指纹本体保留仍可开锁但归属清空",
        (s.unlock_notify == before + 2u) && (lock_integ_last_person() == 0u));
    s12_wait_idle(5200u);

    chk("S12-7 撤销卡权限成功", lock_integ_admin_card_revoke(SESS, CARD_UID10, 10u) == 0);
    sim_card_present(CARD_UID10, 10u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-7 撤销卡权限后卡本体删除并拒绝", s.unlock_notify == before + 2u);
    s12_wait_idle(2200u);
    sim_card_remove();
    s12_wait_idle(300u);

    chk("S12-7 删除指纹模板页 1 受理", lock_integ_admin_fp_delete_begin(SESS, 1u, 1000u) == 0);
    s12_wait_idle(50u);
    lock_integ_admin_status(&st);
    chk("S12-7 删除指纹模板成功且模块释放",
        (st.last_rc == 0) && (st.last_page == 1u) && (sim_fp_module_is_used(1u) == 0));
    sim_finger_page(FP_AUTH_OK, 1u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-7 删除指纹模板后拒绝", s.unlock_notify == before + 2u);
    s12_wait_idle(2200u);

    /* 8. 三种开锁方式仍同时可用（同一镜像/同一上电会话）。 */
    sim_reboot();
    sim_admin_bind_stub(SESS);
    sim_flush_events();
    type_pin_hash("012345");
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-8 三种方式共存：改后密码可开锁", s.unlock_notify == 1u);
    s12_wait_idle(5200u);
    sim_card_present(CARD_A, 4u);
    sim_advance_ms(120u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-8 三种方式共存：刷卡可开锁", s.unlock_notify == 2u);
    s12_wait_idle(5200u);
    sim_card_remove();
    s12_wait_idle(300u);
    sim_finger_page(FP_AUTH_OK, 0u);
    sim_advance_ms(50u);
    sim_flush_events();
    sim_snapshot(&s);
    chk("S12-8 三种方式共存：指纹可开锁", s.unlock_notify == 3u);
    s12_wait_idle(5200u);
    chk("S12-8 全程写事件零异常", g_integ_ev_err == 0u);
    sim_admin_unbind();
}

static int run_tests(void)
{
    fprintf(stderr, "[sim] 链接真实固件：lock_integ.c / lock_auth.c / lock_access.c / lock_pin_policy.c /\n");
    fprintf(stderr, "[sim]   lock_pin_bridge.c / lock_alert.c / lock_alert_port.c / lock_event_window.c /\n");
    fprintf(stderr, "[sim]   keypad_matrix.c / rfid_card.c / hall_sensor.c / rgb_indicator.c /\n");
    fprintf(stderr, "[sim]   beep_timer.c / tts_catalog.c / lock_deadline.c（BSP 用替身）\n");

    scenario_s1();
    scenario_s2();
    scenario_s3();
    scenario_s4();
    scenario_s5();
    scenario_s6_revoke_persist();
    scenario_s7_temp_policy();
    scenario_s8_demo_null_store();
    scenario_s9_alert_dnd();
    scenario_s10_event_reconcile();
    scenario_s11_rfid_uid_record();
    scenario_s12_admin_management();

    fprintf(stderr, "\n[sim] S1~S12 汇总：%d 通过，%d 失败\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* 交互式命令行                                                        */
/* ------------------------------------------------------------------ */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

static int parse_hex_uid(const char *s, uint8_t *out, uint8_t cap)
{
    size_t n = strlen(s);
    size_t i;
    size_t k = 0u;

    if ((n % 2u) != 0u) { return 0; }
    if (n / 2u > cap) { return 0; }
    for (i = 0u; i < n; i += 2u)
    {
        int hi = hexval(s[i]);
        int lo = hexval(s[i + 1u]);
        if (hi < 0 || lo < 0) { return 0; }
        out[k++] = (uint8_t)((hi << 4) | lo);
    }
    return (int)k;
}

static void repl(void)
{
    char line[256];

    fprintf(stderr, "SIM-1 固件模拟器（firmware-host）。输入 help 查看命令，quit 退出。\n");
    for (;;)
    {
        char *cmd;
        char *arg1;
        char *arg2;
        int did = 0;

        fprintf(stderr, "sim> ");
        if (fgets(line, sizeof(line), stdin) == NULL) { break; }
        /* 去 CR/LF */
        line[strcspn(line, "\r\n")] = '\0';
        cmd = strtok(line, " \t");
        if (cmd == NULL) { continue; }
        arg1 = strtok(NULL, " \t");
        arg2 = strtok(NULL, " \t");

        if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0)
        {
            break;
        }
        else if (strcmp(cmd, "help") == 0)
        {
            fprintf(stderr,
                "命令：\n"
                "  key <0-9A-D*#>        模拟按一次键（按下+释放，含消抖）\n"
                "  press <键> / release  仅注入按下 / 释放（配合 advance 手动控制）\n"
                "  card present [A|B|C|D|<hex>]  贴卡（默认 A），随后推进 120ms\n"
                "  card remove           移卡，随后推进 300ms\n"
                "  finger match [页号]|miss|none  注入一次指纹结论（match 可指定命中页号，默认 0），随后推进 50ms\n"
                "  door near|far         注入霍尔电平（near=开门，far=关门），随后推进 60ms\n"
                "  advance <毫秒>        逐 10ms 推进模拟时间\n"
                "  status                打印当前快照\n"
                "  reset                 重新初始化并回到 READY\n"
                "  quit                  退出\n");
            continue;
        }
        else if (strcmp(cmd, "key") == 0 && arg1 != NULL)
        {
            sim_press_key(arg1[0]);
            sim_advance_ms(40u);
            sim_release_all();
            sim_advance_ms(40u);
            did = 1;
        }
        else if (strcmp(cmd, "press") == 0 && arg1 != NULL)
        {
            sim_press_key(arg1[0]);
            did = 1;
        }
        else if (strcmp(cmd, "release") == 0)
        {
            sim_release_all();
            did = 1;
        }
        else if (strcmp(cmd, "card") == 0 && arg1 != NULL && strcmp(arg1, "present") == 0)
        {
            if (arg2 == NULL || strcmp(arg2, "A") == 0) { sim_card_present(CARD_A, 4u); }
            else if (strcmp(arg2, "B") == 0) { sim_card_present(CARD_B, 4u); }
            else if (strcmp(arg2, "C") == 0) { sim_card_present(CARD_C, 4u); }
            else if (strcmp(arg2, "D") == 0) { sim_card_present(CARD_D, 4u); }
            else
            {
                uint8_t uid[10];
                int n = parse_hex_uid(arg2, uid, (uint8_t)sizeof(uid));
                if (n <= 0) { fprintf(stderr, "无效卡号：%s\n", arg2); continue; }
                sim_card_present(uid, (uint8_t)n);
            }
            sim_advance_ms(120u);
            did = 1;
        }
        else if (strcmp(cmd, "card") == 0 && arg1 != NULL && strcmp(arg1, "remove") == 0)
        {
            sim_card_remove();
            sim_advance_ms(300u);
            did = 1;
        }
        else if (strcmp(cmd, "finger") == 0 && arg1 != NULL)
        {
            if (strcmp(arg1, "match") == 0)
            {
                uint16_t page = 0u; /* 默认演示命中页号 0（与 02 演示种子页 0 一致，经 lock_access_fp_lookup 授权） */
                if (arg2 != NULL)
                {
                    long pv = strtol(arg2, NULL, 10);
                    if ((pv >= 0) && (pv <= 999)) { page = (uint16_t)pv; }
                }
                sim_finger_page(FP_AUTH_OK, page);
            }
            else if (strcmp(arg1, "miss") == 0) { sim_finger(FP_AUTH_FAIL); }
            else { sim_finger(FP_AUTH_NONE); }
            sim_advance_ms(50u);
            did = 1;
        }
        else if (strcmp(cmd, "door") == 0 && arg1 != NULL)
        {
            sim_door_raw((uint8_t)((strcmp(arg1, "far") == 0) ? 1u : 0u));
            sim_advance_ms(60u);
            did = 1;
        }
        else if (strcmp(cmd, "advance") == 0 && arg1 != NULL)
        {
            long ms = strtol(arg1, NULL, 10);
            if (ms > 0) { sim_advance_ms((uint32_t)ms); }
            did = 1;
        }
        else if (strcmp(cmd, "status") == 0)
        {
            did = 1;
        }
        else if (strcmp(cmd, "reset") == 0)
        {
            sim_reset();
            did = 1;
        }
        else
        {
            fprintf(stderr, "未知命令：%s（输入 help）\n", cmd);
            continue;
        }

        if (did)
        {
            sim_flush_events();
            sim_print_status();
            /* Windows UCRT 管道默认全缓冲：每命令显式冲刷，保证 Node 桥即时收到 JSON。 */
            fflush(stdout);
        }
    }
}

int main(int argc, char **argv)
{
    const char *mode = (argc > 1) ? argv[1] : "--interactive";

    /* stdout 走管道给 Node 桥时默认全缓冲，会导致 JSON 成块到达、模拟时钟跳秒。
       设为行缓冲，保证每条快照/事件立即送达（host-only，不影响目标固件）。 */
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (strcmp(mode, "--test") == 0)
    {
        return run_tests();
    }
    if (strcmp(mode, "--interactive") == 0)
    {
        sim_reset();
        sim_flush_events();
        sim_print_status();
        repl();
        return 0;
    }
    fprintf(stderr, "用法：%s [--test|--interactive]\n", argv[0]);
    return 2;
}
