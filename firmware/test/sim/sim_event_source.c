/*
 * sim_event_source.c —— 05 永久回归用「真实 lock_integ + SIM 事件源」stdio 桥。
 *
 * 目的（docs/27 §6 D1~D4、docs/30 N2）：
 *   把真实固件编排 lock_integ.c 的事件窗口直接暴露为 Node 侧 EventSource
 *   （syncSnapshot / stat / subscribe 三项能力），使 TCP 回放与重复补传用例
 *   驱动的是真实认证裁决产生的 UNLOCK/DENY，而不是手工构造的事件。
 *
 * 实现说明：
 *   - 本文件在主机构建中直接 #include 真实 firmware/src/app/lock_integ.c，
 *     以只读方式访问其静态 s_evwin / s_access / s_auth；这与复验方
 *     event-observe.c 的观测方式一致，不修改 lock_integ.c 一行。
 *   - 不另起固件实例、不写死事件内容：事件全部来自 lock_integ_loop 的裁决路径。
 *   - 输入经 sim_core（锁芯/键盘/读卡/指纹替身）注入，与 SIM-1 完全同源。
 *
 * 命令（每行一条，\n 结尾；控制行以 "#C " 开头）：
 *   SYNC <afterId>                       → #C {"code","count","gapFrom","gapTo"}
 *                                          随后 count 条事件 JSON（id 升序，真实 format_event）
 *   STAT                                 → #C {"state","cards","fps"}
 *   ADVANCE <ms>                         → 推进模拟时间（10 ms 步进）
 *   DOOR <0|1>                           → 门磁原始电平（0=开门，1=关门）
 *   CARD <hexUid>                        → 卡片在场（4 字节 8 位十六进制）
 *   CARDREMOVE                           → 卡片移开
 *   FINGER <ok|fail|none>                → 指纹一次性结论
 *   FINGERPAGE <page>                    → 与 FINGER ok 组合的命中页号
 *   TYPE <digits>                        → 逐位键入（PIN，末尾自动确认）
 *   LOCKED?                              → #C {"locked":0|1}
 *   NOTIFYFAIL <0|1>                     → 模拟 rtos_app_notify_unlock 入队失败
 *   COUNTS                               → #C {"events","ok","deny","notify","attempts",
 *                                           "state","fail","locked"}
 *   RESET                                → 冷启动（保留内存存储快照）
 *   PING                                 → #C {"ok":1}
 *   QUIT                                 → 退出
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

#include "sim_core.h"
#include "fp_auth.h"
#include "lock_auth.h"
#include "lock_access.h"
#include "lock_event_window.h"

/* 真实固件编排（含静态事件窗口 s_evwin / 存储 s_access / 授权状态 s_auth）。 */
#include "../../src/app/lock_integ.c"

static void emit_event(const lock_event_t *ev)
{
    char json[420];

    if (lock_event_window_format_event(ev, json, sizeof(json)) > 0)
    {
        puts(json);
    }
}


static int parse_hex_uid(const char *hex, uint8_t *out, uint8_t *len)
{
    size_t n = strlen(hex);
    size_t i;

    if ((n != 8u) && (n != 14u) && (n != 20u))
    {
        return 0;
    }
    for (i = 0u; i < n; i += 2u)
    {
        int hi, lo;
        char a = hex[i];
        char b = hex[i + 1u];

        if ((a >= '0') && (a <= '9')) { hi = a - '0'; }
        else if ((a >= 'A') && (a <= 'F')) { hi = a - 'A' + 10; }
        else if ((a >= 'a') && (a <= 'f')) { hi = a - 'a' + 10; }
        else { return 0; }

        if ((b >= '0') && (b <= '9')) { lo = b - '0'; }
        else if ((b >= 'A') && (b <= 'F')) { lo = b - 'A' + 10; }
        else if ((b >= 'a') && (b <= 'f')) { lo = b - 'a' + 10; }
        else { return 0; }

        out[i / 2u] = (uint8_t)((hi << 4) | lo);
    }
    *len = (uint8_t)(n / 2u);
    return 1;
}

static void handle_line(char *line)
{
    char cmd[24];

    if (sscanf(line, "%23s", cmd) != 1)
    {
        return;
    }
    if (strcmp(cmd, "QUIT") == 0)
    {
        exit(0);
    }
    else if (strcmp(cmd, "PING") == 0)
    {
        puts("#C {\"ok\":1}");
    }
    else if (strcmp(cmd, "STAT") == 0)
    {
        printf("#C {\"state\":%u,\"cards\":%u,\"fps\":%u}\n",
               (unsigned)lock_auth_state(&s_auth),
               (unsigned)lock_access_card_count(&s_access),
               (unsigned)lock_access_fp_count(&s_access));
    }
    else if (strcmp(cmd, "COUNTS") == 0)
    {
        /* 计数与结果分类一律走 01 公开只读接口（lock_integ_event_*），
         * 不直接遍历静态窗口，确保与 01 头文件契约一致。
         * integOk=g_integ_ok 为固件“成功计数”诊断值；notify 为真实入队成功次数，
         * 二者在“通知入队失败”缺陷场景可能不相等（交 01 修复，本工具只如实上报）。 */
        printf("#C {\"events\":%u,\"ok\":%u,\"deny\":%u,\"notify\":%u,\"attempts\":%u,"
               "\"integOk\":%u,\"state\":%u,\"fail\":%u,\"locked\":%d}\n",
               (unsigned)lock_integ_event_count(),
               (unsigned)lock_integ_event_result_count((uint8_t)LOCK_EVENT_RESULT_OK),
               (unsigned)lock_integ_event_result_count((uint8_t)LOCK_EVENT_RESULT_DENY),
               (unsigned)sim_unlock_notify_count(),
               (unsigned)g_integ_attempts,
               (unsigned)g_integ_ok,
               (unsigned)lock_auth_state(&s_auth),
               (unsigned)lock_auth_fail_count(&s_auth),
               lock_auth_is_locked_out(&s_auth));
    }
    else if (strcmp(cmd, "LOCKED?") == 0)
    {
        printf("#C {\"locked\":%d}\n", sim_auth_locked_out());
    }
    else if (strcmp(cmd, "SYNC") == 0)
    {
        unsigned long long after = 0ull;

        if (sscanf(line, "%*s %llu", &after) != 1)
        {
            puts("#C {\"code\":7,\"count\":0,\"gapFrom\":0,\"gapTo\":0}");
        }
        else
        {
            lock_event_sync_plan_t plan;
            int rc = lock_event_window_sync_plan(&s_evwin, (lock_sequence_t)after, &plan);

            printf("#C {\"code\":%d,\"count\":%u,\"gapFrom\":%" PRIu64
                   ",\"gapTo\":%" PRIu64 "}\n",
                   rc, (unsigned)plan.count, plan.gap_from, plan.gap_to);
            if (rc == LOCK_EVENT_OK)
            {
                uint32_t idx = 0u;
                uint32_t printed = 0u;
                lock_event_t ev;

                while (lock_event_window_sync_next(&s_evwin, (lock_sequence_t)after,
                                                   &idx, &ev) == 1)
                {
                    emit_event(&ev);
                    printed++;
                }
                if (printed != plan.count)
                {
                    fprintf(stderr, "sim_event_source SYNC count mismatch\n");
                }
            }
        }
    }
    else if (strcmp(cmd, "ADVANCE") == 0)
    {
        unsigned long ms = 0ul;

        if (sscanf(line, "%*s %lu", &ms) == 1)
        {
            sim_advance_ms((uint32_t)ms);
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "DOOR") == 0)
    {
        unsigned v = 1u;

        /* 缺省关门：整机门久开阈值为 5 s，认证回归用例不应被久开告警混入事件号。 */
        if ((sscanf(line, "%*s %u", &v) == 1) && (v <= 1u))
        {
            sim_door_raw((uint8_t)v);
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "CARD") == 0)
    {
        char hex[32];
        uint8_t uid[LOCK_UID_MAX_BYTES];
        uint8_t len = 0u;

        if ((sscanf(line, "%*s %31s", hex) == 1) && parse_hex_uid(hex, uid, &len))
        {
            sim_card_present(uid, len);
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "CARDREMOVE") == 0)
    {
        sim_card_remove();
        puts("#C {\"ok\":1}");
    }
    else if (strcmp(cmd, "FINGER") == 0)
    {
        char v[16];

        if (sscanf(line, "%*s %15s", v) == 1)
        {
            int r = (strcmp(v, "ok") == 0) ? FP_AUTH_OK
                  : ((strcmp(v, "fail") == 0) ? FP_AUTH_FAIL : FP_AUTH_NONE);
            sim_finger(r);
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "FINGERPAGE") == 0)
    {
        unsigned page = 0u;

        if (sscanf(line, "%*s %u", &page) == 1)
        {
            sim_finger_page(FP_AUTH_OK, (uint16_t)page);
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "TYPE") == 0)
    {
        char digits[32];

        if (sscanf(line, "%*s %31s", digits) == 1)
        {
            sim_type_digits(digits);
            sim_press_hash();
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "NOTIFYFAIL") == 0)
    {
        unsigned v = 0u;

        if (sscanf(line, "%*s %u", &v) == 1)
        {
            sim_fail_unlock_notify((v != 0u) ? 1 : 0);
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "RESET") == 0)
    {
        sim_reboot();
        sim_door_raw(1u);      /* 冷启动默认关门并去抖，避免 5 s 门久开告警混入认证事件 */
        sim_advance_ms(100u);
        puts("#C {\"ok\":1}");
    }
    else
    {
        puts("#C {\"ok\":0}");
    }
    fflush(stdout);
}

int main(void)
{
    char line[512];

    setvbuf(stdout, NULL, _IOLBF, 0);
    sim_reset();
    /* 整机门久开阈值为 5 s。认证回归默认关门并等去抖稳定，179 类事件（卡/指纹/PIN）
     * 不受门久开告警占用事件号影响；需要门态的用例用 DOOR 0/1 显式控制。 */
    sim_door_raw(1u);
    sim_advance_ms(100u);

    while (fgets(line, sizeof(line), stdin) != NULL)
    {
        handle_line(line);
        if (feof(stdin)) { break; }
    }
    return 0;
}
