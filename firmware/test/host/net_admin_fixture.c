/*
 * net_admin_fixture.c —— v0.4.0/N1、N3 主机互通用「真实 lock_integ 管理 API + SIM」stdio 桥。
 *
 * 定位（不是 Mock，不替代实板）：
 *   - 直接 #include 真实 firmware/src/app/lock_integ.c，以只读方式访问其静态
 *     s_access / s_auth / s_evwin，管理与认证裁决全部走真实 C 代码；
 *   - 只提供主机互通所需的 stdio 控制面：管理会话口令校验、会话守卫绑定、
 *     lock_integ_admin_* 调用、状态/事件读取、SIM 输入注入与时间推进；
 *   - 板端 ESP-01/TLS 字节通道与 01 的共享入口接线不在本文件内，见交接文档。
 *
 * 命令（每行一条，\n 结尾；控制行以 "#C " 开头）：
 *   AUTH <password>                       → #C {"ok":1,"session":N} / {"ok":0,"code":8|11}
 *   SESSION_CLEAR                         → 取消进行中的管理操作并解绑守卫
 *   PIN_SET <session> <pin> <user>        → #C {"rc":n}
 *   USER_ADD <id> <name>                  → #C {"rc":n}（主机用例准备绑定用户）
 *   CARD_ENROLL <session> <user> <tmoMs>  → #C {"rc":n}
 *   CARD_REVOKE <session> <hexUid>        → #C {"rc":n}
 *   FP_ENROLL <session> <user> <tmoMs>    → #C {"rc":n}
 *   FP_DELETE <session> <page> <tmoMs>    → #C {"rc":n}
 *   UNLOCK <session>                      → #C {"rc":n}（主机替身调用真实 integ_attempt U 路径）
 *   STAT                                  → #C {"state","cards","fps"}
 *   ADMIN_STATUS                          → #C {"active","op","stage","lastRc","lastPage","lastUid","store"}
 *   PWINFO                                → #C {"user":n}
 *   CARDS                                 → #C {"count":n}
 *   CARDLIST <offset>                     → #C {"items":[{"uid":"..","user":n},...]}
 *   FPCNT                                 → #C {"count":n}
 *   FPLIST <afterPage>                    → #C {"items":[{"page":n,"user":n},...]}
 *   EVENTS <afterId>                      → #C {"code","count","gapFrom","gapTo"} + count 行事件 JSON
 *   RESERVE_EVENT                         → #C {"id":n}（为 CARDADD/FPADD 终态事件保留递增号）
 *   ADVANCE <ms>                          → 推进模拟时间
 *   CARD <hexUid> / CARDREMOVE            → SIM 读卡器注入
 *   FINGER <ok|fail|none> / FINGERPAGE <page>
 *   TYPE <digits>                         → SIM 键盘输入 PIN + 确认
 *   STORE <0|1> / STOREFAIL <0|1>         → 存储可用性/写失败注入
 *   NOTIFYFAIL <0|1>
 *   PING / QUIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>

#include "sim_core.h"
#include "fp_auth.h"
#include "lock_auth.h"
#include "lock_access.h"
#include "lock_event_window.h"

#include "../../src/app/lock_integ.c"

static uint32_t g_session_id;
static uint32_t g_auth_fails;
static time_t g_lock_until;
static char g_last_uid_hex[32];

/* 主机夹具用确定性随机源（仅限测试夹具；真实板端绑定硬件 RNG）。 */
static uint32_t g_test_rand_state = 0x12345678u;

static int test_rand_fill(void *ctx, uint8_t *out, uint32_t len)
{
    uint32_t *s = (uint32_t *)ctx;
    uint32_t i;

    if ((s == NULL) || (out == NULL)) { return 0; }
    for (i = 0u; i < len; i++)
    {
        *s = (*s * 1103515245u) + 12345u;
        out[i] = (uint8_t)((*s >> 16) & 0xFFu);
    }
    return 1;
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

static int hexval_c(char c)
{
    if ((c >= '0') && (c <= '9')) { return c - '0'; }
    if ((c >= 'A') && (c <= 'F')) { return c - 'A' + 10; }
    if ((c >= 'a') && (c <= 'f')) { return c - 'a' + 10; }
    return -1;
}

static int parse_hex_fixed(const char *hex, uint8_t *out, size_t n)
{
    size_t i;

    if ((hex == NULL) || (strlen(hex) != n * 2u)) { return 0; }
    for (i = 0u; i < n; i++)
    {
        int hi = hexval_c(hex[i * 2u]);
        int lo = hexval_c(hex[i * 2u + 1u]);
        if ((hi < 0) || (lo < 0)) { return 0; }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

static void emit_event(const lock_event_t *ev)
{
    char json[420];

    if (lock_event_window_format_event(ev, json, sizeof(json)) > 0)
    {
        puts(json);
    }
}

static void print_admin_status(void)
{
    lock_integ_admin_status_t st;

    lock_integ_admin_status(&st);
    printf("#C {\"active\":%u,\"op\":%u,\"stage\":%u,\"lastRc\":%d,\"lastPage\":%u,"
           "\"lastUid\":\"%s\",\"store\":%d}\n",
           (unsigned)st.active, (unsigned)st.op, (unsigned)st.stage,
           st.last_rc, (unsigned)st.last_page,
           g_last_uid_hex, lock_integ_store_ready());
}

static void handle_line(char *line)
{
    char cmd[32];

    if (sscanf(line, "%31s", cmd) != 1)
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
    else if (strcmp(cmd, "PWINFO") == 0)
    {
        printf("#C {\"user\":%" PRIu32 "}\n",
               (uint32_t)lock_access_pin_bound_user(&s_access));
    }
    else if (strcmp(cmd, "ADMIN_STATUS") == 0)
    {
        print_admin_status();
    }
    else if (strcmp(cmd, "AUTH") == 0)
    {
        char pass[128];
        const char *expect = getenv("LOCK_TEST_ADMIN_PASSWORD");
        time_t now = time(NULL);

        if (sscanf(line, "%*s %127s", pass) != 1)
        {
            puts("#C {\"ok\":0,\"code\":8}");
        }
        else if ((expect == NULL) || (strlen(expect) < 15u) || (strlen(expect) > 64u))
        {
            fprintf(stderr, "net_admin_fixture: LOCK_TEST_ADMIN_PASSWORD missing/out of range\n");
            puts("#C {\"ok\":0,\"code\":8}");
        }
        else if ((g_lock_until != 0) && (now < g_lock_until))
        {
            puts("#C {\"ok\":0,\"code\":11}");
        }
        else if (strcmp(pass, expect) != 0)
        {
            g_auth_fails++;
            if (g_auth_fails >= 5u)
            {
                g_lock_until = now + 300;
                printf("#C {\"ok\":0,\"code\":11}\n");
            }
            else
            {
                printf("#C {\"ok\":0,\"code\":8}\n");
            }
        }
        else
        {
            g_auth_fails = 0u;
            g_lock_until = 0;
            if (g_session_id == 0u)
            {
                g_session_id = 100u;
            }
            else
            {
                g_session_id++;
            }
            sim_admin_bind_stub_mask(g_session_id, 0xFFFEu); /* op1..15 全部管理操作（含 op15 改密） */
            printf("#C {\"ok\":1,\"session\":%" PRIu32 "}\n", g_session_id);
        }
    }
    else if (strcmp(cmd, "SESSION_CLEAR") == 0)
    {
        lock_integ_admin_cancel();
        sim_admin_unbind();
        g_session_id = 0u;
        puts("#C {\"ok\":1}");
    }
    else if (strcmp(cmd, "CLOCK") == 0)
    {
        unsigned long sec = 0ul;
        unsigned long tr = 0ul;

        if (sscanf(line, "%*s %lu %lu", &sec, &tr) == 2)
        {
            lock_integ_set_clock((uint32_t)sec, (uint8_t)((tr != 0ul) ? 1u : 0u));
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "MODE_GET") == 0)
    {
        unsigned long sid = 0ul;
        int en = 0;

        if (sscanf(line, "%*s %lu", &sid) == 1)
        {
            int rc = lock_integ_admin_mode_peek_get((uint32_t)sid, &en);
            printf("#C {\"rc\":%d,\"enabled\":%d}\n", rc, (en != 0) ? 1 : 0);
        }
        else
        {
            puts("#C {\"rc\":-1,\"enabled\":0}");
        }
    }
    else if (strcmp(cmd, "MODE_SET") == 0)
    {
        unsigned long sid = 0ul;
        unsigned long flag = 0ul;

        if (sscanf(line, "%*s %lu %lu", &sid, &flag) == 2)
        {
            int rc = lock_integ_admin_mode_peek_set((uint32_t)sid, (flag != 0ul) ? 1 : 0);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "TEMP_ADD") == 0)
    {
        unsigned long sid = 0ul;
        unsigned long exp = 0ul;
        unsigned long mu = 0ul;
        char pin[24];
        char ref[24];

        if ((sscanf(line, "%*s %lu %23s %lu %lu", &sid, pin, &exp, &mu) == 4) &&
            (mu <= 255ul))
        {
            memset(ref, 0, sizeof(ref));
            {
                int rc = lock_integ_admin_temp_add((uint32_t)sid, pin, (uint32_t)exp,
                                                   (uint16_t)mu, ref, sizeof(ref));
                printf("#C {\"rc\":%d}\n", rc);
            }
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "TEMP_LIST") == 0)
    {
        unsigned long sid = 0ul;
        uint16_t cnt = 0u;

        if (sscanf(line, "%*s %lu", &sid) == 1)
        {
            int rc = lock_integ_admin_temp_list((uint32_t)sid, &cnt);
            printf("#C {\"rc\":%d,\"count\":%u}\n", rc, (unsigned)cnt);
        }
        else
        {
            puts("#C {\"rc\":-1,\"count\":0}");
        }
    }
    else if (strcmp(cmd, "TEMP_GET") == 0)
    {
        unsigned long sid = 0ul;
        unsigned long idx = 0ul;
        lock_pin_temp_view_t v;

        memset(&v, 0, sizeof(v));
        if ((sscanf(line, "%*s %lu %lu", &sid, &idx) == 2) && (idx <= 255ul))
        {
            int rc = lock_integ_admin_temp_get((uint32_t)sid, (uint8_t)idx, &v);
            printf("#C {\"rc\":%d,\"ref\":\"%s\",\"expireSec\":%" PRIu32
                   ",\"maxUses\":%u,\"left\":%u}\n",
                   rc, v.ref, (uint32_t)v.expire_sec,
                   (unsigned)v.max_uses, (unsigned)v.left);
        }
        else
        {
            puts("#C {\"rc\":-1,\"ref\":\"\",\"expireSec\":0,\"maxUses\":0,\"left\":0}");
        }
    }
    else if (strcmp(cmd, "TEMP_DEL") == 0)
    {
        unsigned long sid = 0ul;
        char ref[32];

        if (sscanf(line, "%*s %lu %31s", &sid, ref) == 2)
        {
            int rc = lock_integ_admin_temp_del((uint32_t)sid, ref);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "TEMP_CLR") == 0)
    {
        unsigned long sid = 0ul;

        if (sscanf(line, "%*s %lu", &sid) == 1)
        {
            int rc = lock_integ_admin_temp_clear((uint32_t)sid);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "PIN_SET") == 0)
    {
        unsigned long sid = 0ul;
        unsigned long uid = 0ul;
        char pin[16];

        if (sscanf(line, "%*s %lu %15s %lu", &sid, pin, &uid) == 3)
        {
            int rc = lock_integ_admin_pin_set((uint32_t)sid, pin, (uint32_t)uid);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "SETAPW") == 0)
    {
        unsigned long sid = 0ul;
        unsigned long iter = 0ul;
        char salt_hex[64];
        char hash_hex[128];
        uint8_t salt[LOCK_ACCESS_ADMIN_SALT_LEN];
        uint8_t hash[LOCK_ACCESS_ADMIN_HASH_LEN];

        if ((sscanf(line, "%*s %lu %63s %127s %lu", &sid, salt_hex, hash_hex, &iter) == 4) &&
            parse_hex_fixed(salt_hex, salt, LOCK_ACCESS_ADMIN_SALT_LEN) &&
            parse_hex_fixed(hash_hex, hash, LOCK_ACCESS_ADMIN_HASH_LEN) &&
            (iter >= 1ul) && (iter <= 1000000ul))
        {
            /* 走真实管理入口：会话守卫 + 落盘（失败回滚）。夹具用预置摘要，不涉及 mbedtls。 */
            int rc = lock_integ_admin_cred_store((uint32_t)sid, salt,
                        (uint8_t)LOCK_ACCESS_ADMIN_SALT_LEN, hash,
                        (uint8_t)LOCK_ACCESS_ADMIN_HASH_LEN, (uint32_t)iter);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "ADMIN_CRED") == 0)
    {
        uint8_t s[LOCK_ACCESS_ADMIN_SALT_LEN];
        uint8_t h[LOCK_ACCESS_ADMIN_HASH_LEN];
        uint8_t sl = 0u;
        uint8_t hl = 0u;
        uint32_t it = 0u;
        int set = 0;

        memset(s, 0, sizeof(s));
        memset(h, 0, sizeof(h));
        (void)lock_access_admin_cred_get(&s_access, s, &sl, h, &hl, &it, &set);
        if (set != 0)
        {
            printf("#C {\"set\":1,\"iter\":%lu,\"hash\":\"%02X%02X%02X%02X\"}\n",
                   (unsigned long)it, h[0], h[1], h[2], h[3]);
        }
        else
        {
            puts("#C {\"set\":0,\"iter\":0,\"hash\":\"\"}");
        }
    }
    else if (strcmp(cmd, "USER_ADD") == 0)
    {
        unsigned long uid = 0ul;
        char name[64];

        if (sscanf(line, "%*s %lu %63s", &uid, name) == 2)
        {
            int rc = lock_integ_user_add_with_id((uint32_t)uid, name);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "CARD_ENROLL") == 0)
    {
        unsigned long sid = 0ul;
        unsigned long uid = 0ul;
        unsigned long tmo = 0ul;

        if (sscanf(line, "%*s %lu %lu %lu", &sid, &uid, &tmo) == 3)
        {
            int rc = lock_integ_admin_card_enroll_begin((uint32_t)sid, (uint32_t)uid, (uint32_t)tmo);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "CARD_REVOKE") == 0)
    {
        unsigned long sid = 0ul;
        char hex[32];
        uint8_t uid[LOCK_UID_MAX_BYTES];
        uint8_t len = 0u;

        if ((sscanf(line, "%*s %lu %31s", &sid, hex) == 2) && parse_hex_uid(hex, uid, &len))
        {
            int rc = lock_integ_admin_card_revoke((uint32_t)sid, uid, len);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "FP_ENROLL") == 0)
    {
        unsigned long sid = 0ul;
        unsigned long uid = 0ul;
        unsigned long tmo = 0ul;

        if (sscanf(line, "%*s %lu %lu %lu", &sid, &uid, &tmo) == 3)
        {
            int rc = lock_integ_admin_fp_enroll_begin((uint32_t)sid, (uint32_t)uid, (uint32_t)tmo);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "FP_DELETE") == 0)
    {
        unsigned long sid = 0ul;
        unsigned long page = 0ul;
        unsigned long tmo = 0ul;

        if (sscanf(line, "%*s %lu %lu %lu", &sid, &page, &tmo) == 3)
        {
            int rc = lock_integ_admin_fp_delete_begin((uint32_t)sid, (uint16_t)page, (uint32_t)tmo);
            printf("#C {\"rc\":%d}\n", rc);
        }
        else
        {
            puts("#C {\"rc\":-1}");
        }
    }
    else if (strcmp(cmd, "UNLOCK") == 0)
    {
        unsigned long sid = 0ul;

        if (sscanf(line, "%*s %lu", &sid) != 1)
        {
            puts("#C {\"rc\":-1}");
        }
        else if ((g_session_id == 0u) || ((uint32_t)sid != g_session_id))
        {
            puts("#C {\"rc\":-8}");
        }
        else if ((s_mgmt_active != 0u) || (lock_auth_state(&s_auth) != LOCK_AUTH_STATE_IDLE))
        {
            puts("#C {\"rc\":-23}");
        }
        else
        {
            /* 主机替身：板端共享入口由 01 接线，这里复用真实 integ_attempt 的 U 路径。 */
            uint32_t before = g_integ_ok;
            integ_attempt(LOCK_AUTH_METHOD_PIN, 'U', LOCK_EVENT_METHOD_REMOTE, 1,
                          sim_now_ms(), 0u, 0u, NULL, 0u);
            printf("#C {\"rc\":%d}\n", (g_integ_ok > before) ? 0 : 1);
        }
    }
    else if (strcmp(cmd, "CARDS") == 0)
    {
        printf("#C {\"count\":%u}\n", (unsigned)lock_access_card_count(&s_access));
    }
    else if (strcmp(cmd, "CARDLIST") == 0)
    {
        unsigned long off = 0ul;
        uint16_t i;
        int first = 1;

        (void)sscanf(line, "%*s %lu", &off);
        printf("#C {\"items\":[");
        for (i = 0u; i < s_access.card_count; i++)
        {
            char hex[LOCK_ACCESS_UID_MAX * 2u + 1u];
            uint8_t j;
            uint8_t len = s_access.cards[i].uid_len;

            if (len > LOCK_ACCESS_UID_MAX) { len = LOCK_ACCESS_UID_MAX; }
            if ((uint32_t)i < (uint32_t)off) { continue; }
            for (j = 0u; j < len; j++)
            {
                snprintf(hex + (size_t)j * 2u, 3u, "%02X", s_access.cards[i].uid[j]);
            }
            hex[(size_t)len * 2u] = '\0';
            if (first == 0) { putchar(','); }
            first = 0;
            printf("{\"uid\":\"%s\",\"user\":%" PRIu32 "}", hex, s_access.cards[i].user_id);
        }
        puts("]}");
    }
    else if (strcmp(cmd, "FPCNT") == 0)
    {
        printf("#C {\"count\":%u}\n", (unsigned)lock_access_fp_count(&s_access));
    }
    else if (strcmp(cmd, "FPLIST") == 0)
    {
        unsigned long after = 0ul;
        uint16_t i;
        int first = 1;

        (void)sscanf(line, "%*s %lu", &after);
        printf("#C {\"items\":[");
        for (i = 0u; i < s_access.fp_count; i++)
        {
            if ((unsigned long)s_access.fps[i].page <= after) { continue; }
            if (first == 0) { putchar(','); }
            first = 0;
            printf("{\"page\":%u,\"user\":%" PRIu32 "}",
                   (unsigned)s_access.fps[i].page, s_access.fps[i].user_id);
        }
        puts("]}");
    }
    else if (strcmp(cmd, "EVENTS") == 0)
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
            rc = lock_event_window_sync_plan(&s_evwin, (lock_sequence_t)after, &plan);
            printf("#C {\"code\":%d,\"count\":%u,\"gapFrom\":%" PRIu64 ",\"gapTo\":%" PRIu64 "}\n",
                   rc, (unsigned)plan.count, plan.gap_from, plan.gap_to);
            if (rc == LOCK_EVENT_OK)
            {
                uint32_t idx = 0u;
                lock_event_t ev;
                while (lock_event_window_sync_next(&s_evwin, (lock_sequence_t)after, &idx, &ev) == 1)
                {
                    emit_event(&ev);
                }
            }
        }
    }
    else if (strcmp(cmd, "RESERVE_EVENT") == 0)
    {
        uint64_t id = s_evwin.last_id + 1u;
        s_evwin.last_id = id;
        printf("#C {\"id\":%" PRIu64 "}\n", id);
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
    else if (strcmp(cmd, "CARD") == 0)
    {
        char hex[32];
        uint8_t uid[LOCK_UID_MAX_BYTES];
        uint8_t len = 0u;

        if ((sscanf(line, "%*s %31s", hex) == 1) && parse_hex_uid(hex, uid, &len))
        {
            sim_card_present(uid, len);
            strncpy(g_last_uid_hex, hex, sizeof(g_last_uid_hex) - 1u);
            g_last_uid_hex[sizeof(g_last_uid_hex) - 1u] = '\0';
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
    else if (strcmp(cmd, "STORE") == 0)
    {
        unsigned v = 0u;
        if (sscanf(line, "%*s %u", &v) == 1)
        {
            sim_store_set_enabled((v != 0u) ? 1 : 0);
            puts("#C {\"ok\":1}");
        }
        else
        {
            puts("#C {\"ok\":0}");
        }
    }
    else if (strcmp(cmd, "STOREFAIL") == 0)
    {
        unsigned v = 0u;
        if (sscanf(line, "%*s %u", &v) == 1)
        {
            sim_store_fail_writes((v != 0u) ? 1 : 0);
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
    else if (strcmp(cmd, "FPDELAY") == 0)
    {
        unsigned v = 0u;
        if (sscanf(line, "%*s %u", &v) == 1)
        {
            sim_fp_admin_set_delay((uint32_t)v);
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
        g_session_id = 0u;
        g_auth_fails = 0u;
        g_lock_until = 0;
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
    {
        lock_pin_random_if_t rif;
        rif.ctx = &g_test_rand_state;
        rif.fill = test_rand_fill;
        lock_integ_bind_random(&rif);
    }
    memset(g_last_uid_hex, 0, sizeof(g_last_uid_hex));

    while (fgets(line, sizeof(line), stdin) != NULL)
    {
        handle_line(line);
        if (feof(stdin)) { break; }
    }
    return 0;
}
