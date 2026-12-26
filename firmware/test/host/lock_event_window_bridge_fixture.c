/*
 * lock_event_window_bridge_fixture.c —— 测试用真实 C 事件窗口 stdio 桥。
 *
 * 仅用于主机自动化联调（等价于 06B sim-bridge 在同一 C 模拟器实例上提供的
 * syncSnapshot/stat/subscribe 三项能力的最小替身）：
 *   - 进程内只创建一个 lock_event_window_t 静态实例与一套状态/时钟输入，
 *     不另起固件实例、不写死事件内容；
 *   - 事件行是 lock_event_window_format_event() 的原始输出，Node 直接解析；
 *   - 控制行以 "#C " 开头（JSON），不混入事件字段。
 *
 * 命令（每行一条，\n 结尾）：
 *   SYNC <afterId>                                  → #C {"code","count","gapFrom","gapTo"}
 *                                                     随后 count 条事件 JSON 行（id 升序）
 *   STAT                                            → #C {"state","cards","fps"}
 *   SETSTATE <state> <cards> <fps>                  → #C {"ok":1}
 *   RECORD <occurredMs> <P|R|F|U|T> <personId> <credentialRef> <ok|deny> <0|1>
 *                                                   → #C {"ok":1,"id":n}；成功产生事件时
 *                                                     追加一行事件 JSON（新增事件流）
 *   RECORD_UID <occurredMs> <personId> <hexUid> <ok|deny> <0|1>
 *                                                   → 同上（R 刷卡，UID 8/14/20 位大写十六进制）
 *   FILL <count>                                    → 批量写入 denied 事件（仅压力/淘汰用，
 *                                                     不输出事件流行）
 *   PING                                            → #C {"ok":1}
 *   QUIT                                            → 退出
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "lock_event_window.h"

static lock_event_window_t g_window;
static uint32_t g_state = 0u;
static uint32_t g_cards = 12u;
static uint32_t g_fps = 3u;

static void emit_event(const lock_event_t *ev)
{
    char json[420];

    if (lock_event_window_format_event(ev, json, sizeof(json)) > 0)
    {
        puts(json);
    }
}

static int parse_trusted(const char *s)
{
    return (strcmp(s, "1") == 0) ? 1 : 0;
}

static int parse_ok(const char *s)
{
    return (strcmp(s, "ok") == 0) ? 1 : 0;
}

static int hex_nibble(char c)
{
    if ((c >= '0') && (c <= '9')) { return c - '0'; }
    if ((c >= 'A') && (c <= 'F')) { return c - 'A' + 10; }
    return -1;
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
        int hi = hex_nibble(hex[i]);
        int lo = hex_nibble(hex[i + 1u]);
        if ((hi < 0) || (lo < 0))
        {
            return 0;
        }
        out[i / 2u] = (uint8_t)((hi << 4) | lo);
    }
    *len = (uint8_t)(n / 2u);
    return 1;
}

static void handle_line(char *line)
{
    char cmd[24];
    char method_ch = '?';
    char verdict[16];
    char trust_s[8];
    char hex[32];
    unsigned long long occurred = 0ull;
    unsigned long pid = 0ul;
    unsigned long cred = 0ul;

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
               (unsigned)g_state, (unsigned)g_cards, (unsigned)g_fps);
    }
    else if (strcmp(cmd, "SETSTATE") == 0)
    {
        unsigned s = 0u, c = 0u, f = 0u;
        if (sscanf(line, "%*s %u %u %u", &s, &c, &f) == 3)
        {
            g_state = s;
            g_cards = c;
            g_fps = f;
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "SYNC") == 0)
    {
        unsigned long long after = 0ull;
        lock_event_sync_plan_t plan;
        int rc;

        if (sscanf(line, "%*s %llu", &after) != 1)
        {
            puts("#C {\"code\":7,\"count\":0,\"gapFrom\":0,\"gapTo\":0}");
        }
        else
        {
            rc = lock_event_window_sync_plan(&g_window, (lock_sequence_t)after, &plan);
            printf("#C {\"code\":%d,\"count\":%u,\"gapFrom\":%" PRIu64
                   ",\"gapTo\":%" PRIu64 "}\n",
                   rc, (unsigned)plan.count, plan.gap_from, plan.gap_to);
            if (rc == LOCK_EVENT_OK)
            {
                uint32_t idx = 0u;
                uint32_t printed = 0u;
                lock_event_t ev;
                while (lock_event_window_sync_next(&g_window, (lock_sequence_t)after,
                                                   &idx, &ev) == 1)
                {
                    emit_event(&ev);
                    printed++;
                }
                if (printed != plan.count)
                {
                    fprintf(stderr, "fixture SYNC count mismatch\n");
                }
            }
        }
    }
    else if (strcmp(cmd, "RECORD") == 0)
    {
        if (sscanf(line, "%*s %llu %c %lu %lu %15s %7s",
                   &occurred, &method_ch, &pid, &cred, verdict, trust_s) == 6)
        {
            uint8_t method = lock_event_window_method_from_char(method_ch);
            uint8_t result = parse_ok(verdict) ? LOCK_EVENT_RESULT_OK : LOCK_EVENT_RESULT_DENY;
            uint64_t id = lock_event_window_record(&g_window, (uint64_t)occurred,
                                                   method, (uint32_t)pid, (uint32_t)cred,
                                                   result, (uint8_t)parse_trusted(trust_s));
            if (id != 0u)
            {
                lock_event_t ev;
                printf("#C {\"ok\":1,\"id\":%" PRIu64 "}\n", id);
                if (lock_event_window_find(&g_window, id, &ev) == 1)
                {
                    emit_event(&ev);
                }
            }
            else
            {
                puts("#C {\"ok\":0,\"id\":0}");
            }
        }
        else
        {
            puts("#C {\"ok\":0,\"id\":0}");
        }
    }
    else if (strcmp(cmd, "RECORD_UID") == 0)
    {
        if (sscanf(line, "%*s %llu %lu %31s %15s %7s",
                   &occurred, &pid, hex, verdict, trust_s) == 5)
        {
            uint8_t uid[LOCK_UID_MAX_BYTES];
            uint8_t uid_len = 0u;
            uint8_t result = parse_ok(verdict) ? LOCK_EVENT_RESULT_OK : LOCK_EVENT_RESULT_DENY;
            uint64_t id = 0u;
            if (parse_hex_uid(hex, uid, &uid_len))
            {
                id = lock_event_window_record_uid(&g_window, (uint64_t)occurred,
                                                  LOCK_EVENT_METHOD_CARD, (uint32_t)pid,
                                                  uid, uid_len, result,
                                                  (uint8_t)parse_trusted(trust_s));
            }
            if (id != 0u)
            {
                lock_event_t ev;
                printf("#C {\"ok\":1,\"id\":%" PRIu64 "}\n", id);
                if (lock_event_window_find(&g_window, id, &ev) == 1)
                {
                    emit_event(&ev);
                }
            }
            else
            {
                puts("#C {\"ok\":0,\"id\":0}");
            }
        }
        else
        {
            puts("#C {\"ok\":0,\"id\":0}");
        }
    }
    else if (strcmp(cmd, "FILL") == 0)
    {
        unsigned long n = 0ul;
        unsigned long i;
        uint64_t last = 0u;
        if (sscanf(line, "%*s %lu", &n) == 1)
        {
            for (i = 0ul; i < n; i++)
            {
                last = lock_event_window_record(&g_window, 1700000000000ULL + (uint64_t)i,
                                                LOCK_EVENT_METHOD_PIN, 0u, 0u,
                                                LOCK_EVENT_RESULT_DENY, 1u);
            }
            printf("#C {\"ok\":1,\"last\":%" PRIu64 ",\"retained\":%u}\n",
                   last, (unsigned)lock_event_window_count(&g_window));
        }
        else
        {
            puts("#C {\"ok\":0,\"last\":0,\"retained\":0}");
        }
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

    lock_event_window_init(&g_window);
    setvbuf(stdout, NULL, _IOLBF, 0);

    while (fgets(line, sizeof(line), stdin) != NULL)
    {
        handle_line(line);
        if (feof(stdin)) { break; }
    }
    return 0;
}
