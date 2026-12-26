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
    chk("S2 4990ms 截止时刻不续期", s.deadline_ms == d);
    chk("S2 4990ms 仍在已开锁窗口", s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED);

    sim_advance_ms(10u);           /* 推进到 deadline（=5000 ms） */
    sim_flush_events();
    sim_snapshot(&s);
    chk("S2 5000ms 到期回待机", s.auth_state == (uint32_t)LOCK_AUTH_STATE_IDLE);
    chk("S2 全程只一次开锁", s.unlock_notify == 1u);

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
    before = s.unlock_notify;
    d = s.deadline_ms;

    /* 锁定期输入正确码：仍拒绝 */
    sim_type_digits("123456");
    sim_press_hash();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 锁定期正确码仍拒绝", (s.unlock_notify == before) && (s.auth_state == (uint32_t)LOCK_AUTH_STATE_LOCKOUT));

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

    /* 到期后正确码恢复开锁 */
    sim_type_digits("123456");
    sim_press_hash();
    sim_flush_events();
    sim_snapshot(&s);
    chk("S5 到期后正确码恢复开锁", (s.unlock_notify == before + 1u) &&
        (s.auth_state == (uint32_t)LOCK_AUTH_STATE_UNLOCKED));
    sim_print_status();
}

static int run_tests(void)
{
    fprintf(stderr, "[sim] 链接真实固件：lock_integ.c / lock_auth.c / lock_cred.c / key_input.c\n");
    fprintf(stderr, "[sim]   keypad_matrix.c / rfid_card.c / hall_sensor.c / rgb_indicator.c /\n");
    fprintf(stderr, "[sim]   beep_timer.c / tts_catalog.c / lock_deadline.c（BSP 用替身）\n");

    scenario_s1();
    scenario_s2();
    scenario_s3();
    scenario_s4();
    scenario_s5();

    fprintf(stderr, "\n[sim] S1~S5 汇总：%d 通过，%d 失败\n", g_pass, g_fail);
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
                "  finger match [页号]|miss|none  注入一次指纹结论（match 可指定命中页号，默认 1），随后推进 50ms\n"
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
                uint16_t page = 1u; /* 默认演示命中页号 1（仅演示口径；按页号查权限待 02 接入） */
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
