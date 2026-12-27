/*
 * net_host_client.c —— 主机侧板端链路验证客户端（不是生产固件）。
 *
 * 目的：用与板端相同的 C 代码（net_tls.c + net_board.c + net_auth.c + vendored
 *       Mbed TLS 3.6.8 最小配置）通过 TCP 连接真实 Node 网关，验证 TLS 1.3 双向证书、
 *       HELLO/SYNC/STAT 就绪、AUTH、SETPW/CARDADD/CARDDEL/FPADD/FPDEL/UNLOCK 协议链路。
 * 边界：传输用主机 socket 代替 ESP-01 + net_esp_sta；管理操作结果用脚本化回调代替
 *       01 的 rtos_admin/lock_integ（真实 C 管理链路已在 server/test/v6-host-e2e.test.js 验证）；
 *       不替代实板验收。
 */
/* Linux/WSL 下 -std=c11 不暴露 getaddrinfo/nanosleep 声明，需显式声明 POSIX 2008。 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "net_tls.h"
#include "net_board.h"
#include "net_auth.h"

#ifdef _WIN32
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#else
typedef int sock_t;
#define BAD_SOCK (-1)
#endif

#define MAX_PEM 8192
#define MAX_EVENTS 16

typedef struct
{
    uint32_t req_id;
    uint8_t op;
    uint32_t user_id;
    uint32_t timeout_ms;
    uint16_t page;
    uint8_t uid[10];
    uint8_t uid_len;
    char pin[LOCK_PIN_TEXT_CAP];
    uint32_t ready_at_ms;
    int32_t rc;
    uint16_t res_page;
    uint8_t res_uid[10];
    uint8_t res_uid_len;
    uint8_t active;
    uint8_t accepted;       /* 异步录入已回 ACCEPTED */
    uint32_t accept_at_ms;
    uint32_t final_at_ms;
    /* TEMPPW / MODE（op8..14）请求补充字段与脚本化查询结果（docs/43 §3）。 */
    uint32_t expire_sec;
    uint16_t max_uses;
    uint8_t index;
    uint8_t flag;
    char ref[NET_BOARD_TEMP_REF_CAP];
    uint16_t res_count;
    uint8_t res_flag;
    uint32_t res_expire;
    uint16_t res_max_uses;
    uint8_t res_left;
    char res_ref[NET_BOARD_TEMP_REF_CAP];
} pending_admin_t;

typedef struct
{
    sock_t sock;
    net_tls_t tls;
    net_board_t board;
    uint32_t now_ms;
    uint8_t untrusted_time;
    uint8_t tcp_connected;
    uint32_t tls_state;
    uint8_t board_started;
    uint32_t board_state;
    uint8_t tx_completed;
    net_auth_cfg_t auth;
    uint8_t salt[NET_AUTH_SALT_MAX];
    uint8_t hash[NET_AUTH_HASH_MAX];
    uint32_t auth_iter;

    pending_admin_t admin;
    uint32_t next_req_id;
    uint32_t admin_session;
    uint16_t cards;
    uint16_t fps;
    uint32_t pw_bound_user;
    /* TEMPPW / MODE 脚本化状态（仅主机互通替身；不替代真实 lock_integ，见 net-board-tls.test.js）。 */
    uint8_t mode_peek;
    uint16_t temp_count;
    char temp_ref[NET_BOARD_TEMP_REF_CAP];
    uint32_t temp_expire;
    uint16_t temp_max_uses;

    net_board_event_t events[MAX_EVENTS];
    uint8_t event_count;
    uint64_t last_event_id;

    uint32_t base_unix;
    uint64_t time_offset_ms;
    uint8_t time_set_flag;
    uint32_t time_unix;
} client_t;

static client_t g;

/* ---- 工具 ---- */

static uint64_t now_ms_host(void)
{
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
#endif
}

static uint32_t now_unix_host(void)
{
#ifdef _WIN32
    return (uint32_t)(time(NULL));
#else
    return (uint32_t)time(NULL);
#endif
}

static int rng_host(void *ctx, uint8_t *out, size_t len)
{
    (void)ctx;
#ifdef _WIN32
    {
        HCRYPTPROV prov = 0;
        if (!CryptAcquireContextA(&prov, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
        {
            return -1;
        }
        if (!CryptGenRandom(prov, (DWORD)len, out))
        {
            CryptReleaseContext(prov, 0);
            return -1;
        }
        CryptReleaseContext(prov, 0);
        return 0;
    }
#else
    {
        FILE *f = fopen("/dev/urandom", "rb");
        size_t got = 0;
        if (f == NULL) { return -1; }
        got = fread(out, 1, len, f);
        fclose(f);
        return (got == len) ? 0 : -1;
    }
#endif
}

static uint32_t time_cb(void *ctx)
{
    client_t *c = (client_t *)ctx;
    if (c->untrusted_time != 0u)
    {
        return 0u;
    }
    if (c->time_set_flag != 0u)
    {
        return c->time_unix;
    }
    return c->base_unix + (uint32_t)((now_ms_host() - c->time_offset_ms) / 1000u);
}

static int read_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    if (f == NULL) { return -1; }
    n = fread(buf, 1, cap - 1u, f);
    fclose(f);
    buf[n] = '\0';
    return 0;
}

static int hex_to_bytes(const char *hex, uint8_t *out, size_t cap, uint8_t *out_len)
{
    size_t n = strlen(hex);
    size_t i;
    if ((n % 2u) != 0u || (n / 2u) > cap) { return -1; }
    for (i = 0u; i < n; i += 2u)
    {
        unsigned v = 0u;
        if (sscanf(hex + i, "%2x", &v) != 1) { return -1; }
        out[i / 2u] = (uint8_t)v;
    }
    *out_len = (uint8_t)(n / 2u);
    return 0;
}

/* ---- socket 传输 ---- */

static int sock_send_all(const uint8_t *data, size_t len)
{
    size_t off = 0u;
    uint64_t start = now_ms_host();
    while (off < len)
    {
        int n;
#ifdef _WIN32
        n = send(g.sock, (const char *)(data + off), (int)(len - off), 0);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK)
#else
        n = (int)send(g.sock, data + off, len - off, 0);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
#endif
        {
            if (now_ms_host() - start > 2000u)
            {
                return (off == 0u) ? NET_TLS_IO_BUSY : -1;
            }
            if (off == 0u)
            {
                return NET_TLS_IO_BUSY;
            }
            continue;
        }
        return -1;
    }
    return 0;
}

static int tls_tx(void *io, const uint8_t *data, size_t len)
{
    int rc;
    (void)io;
    rc = sock_send_all(data, len);
    if (rc == 0)
    {
        g.tx_completed = 1u;
    }
    return rc;
}

/* ---- net_board ops（脚本化替身，仅主机验证） ---- */

static int op_stat(void *user, uint8_t *state, uint16_t *cards, uint16_t *fps)
{
    client_t *c = (client_t *)user;
    *state = 0u;
    *cards = c->cards;
    *fps = c->fps;
    return 0;
}

static int op_password_verify(void *user, const char *password, size_t len)
{
    client_t *c = (client_t *)user;
    int rc = net_auth_verify_pbkdf2_sha256(&c->auth, password, len);
    return (rc == 1) ? 1 : 0;
}

static int op_lockout_load(void *user, uint8_t *fails, uint32_t *until_unix)
{
    (void)user;
    *fails = 0u;
    *until_unix = 0u;
    return 0;
}

static int op_lockout_save(void *user, uint8_t fails, uint32_t until_unix)
{
    (void)user;
    (void)fails;
    (void)until_unix;
    return 0;
}

static int op_session_open(void *user, uint32_t session_id, uint32_t op_mask)
{
    client_t *c = (client_t *)user;
    c->admin_session = session_id;
    printf("SESSION_OPEN %u mask=0x%x\n", (unsigned)session_id, (unsigned)op_mask);
    fflush(stdout);
    return 0;
}

static void op_session_close(void *user, uint32_t session_id)
{
    client_t *c = (client_t *)user;
    printf("SESSION_CLOSE %u\n", (unsigned)session_id);
    fflush(stdout);
    c->admin_session = 0u;
}

static int op_admin_submit(void *user, const net_board_admin_req_t *req)
{
    client_t *c = (client_t *)user;
    if (c->admin.active != 0u)
    {
        return -2;
    }
    memset(&c->admin, 0, sizeof(c->admin));
    c->admin.active = 1u;
    c->admin.req_id = req->req_id;
    c->admin.op = req->op;
    c->admin.user_id = req->user_id;
    c->admin.timeout_ms = req->timeout_ms;
    c->admin.page = req->page;
    memcpy(c->admin.uid, req->uid, sizeof(c->admin.uid));
    c->admin.uid_len = req->uid_len;
    memcpy(c->admin.pin, req->pin, sizeof(c->admin.pin));
    c->admin.expire_sec = req->expire_sec;
    c->admin.max_uses = req->max_uses;
    c->admin.index = req->index;
    c->admin.flag = req->flag;
    memcpy(c->admin.ref, req->ref, sizeof(c->admin.ref));

    c->admin.accepted = 0u;
    c->admin.accept_at_ms = c->now_ms + 20u;
    c->admin.final_at_ms = c->now_ms + 60u;
    c->admin.rc = 0;
    if (req->op == NET_BOARD_OP_PIN_SET)
    {
        if (strcmp(req->pin, "000000") == 0) { c->admin.rc = -1; }
        else if (req->user_id == 998u) { c->admin.rc = -5; }
        else if (req->user_id == 999u) { c->admin.rc = -3; }
        else { c->pw_bound_user = req->user_id; }
    }
    else if (req->op == NET_BOARD_OP_CARD_ENROLL)
    {
        c->admin.res_uid[0] = 0x1Au; c->admin.res_uid[1] = 0x2Bu;
        c->admin.res_uid[2] = 0x3Cu; c->admin.res_uid[3] = 0x4Du;
        c->admin.res_uid_len = 4u;
        if (req->user_id == 999u) { c->admin.rc = -3; }
        else { c->cards++; }
    }
    else if (req->op == NET_BOARD_OP_CARD_REVOKE)
    {
        if ((req->uid_len == 4u) && (req->uid[0] == 0u) && (req->uid[1] == 0u) &&
            (req->uid[2] == 0u) && (req->uid[3] == 0u))
        {
            c->admin.rc = -3;
        }
        else if (c->cards > 0u)
        {
            c->cards--;
        }
    }
    else if (req->op == NET_BOARD_OP_FP_ENROLL)
    {
        c->admin.res_page = 3u;
        c->fps++;
    }
    else if (req->op == NET_BOARD_OP_FP_DELETE)
    {
        if (req->page == 999u) { c->admin.rc = -3; }
        else if (c->fps > 0u) { c->fps--; }
    }
    else if (req->op == NET_BOARD_OP_REMOTE_UNLOCK)
    {
        if (c->admin_session == 0u) { c->admin.rc = -8; }
        else if (c->pw_bound_user == 999u) { c->admin.rc = -23; }
    }
    else if (req->op == NET_BOARD_OP_MODE_PEEK_GET)
    {
        c->admin.res_flag = c->mode_peek;
    }
    else if (req->op == NET_BOARD_OP_MODE_PEEK_SET)
    {
        c->mode_peek = req->flag;
    }
    else if (req->op == NET_BOARD_OP_TEMP_ADD)
    {
        if (strcmp(req->pin, "999999") == 0) { c->admin.rc = 6; } /* 模拟与有效临时码重复 → 10 */
        else
        {
            c->temp_count++;
            strcpy(c->temp_ref, "t0123456789abcdef");
            c->temp_expire = req->expire_sec;
            c->temp_max_uses = req->max_uses;
        }
    }
    else if (req->op == NET_BOARD_OP_TEMP_LIST)
    {
        c->admin.res_count = c->temp_count;
    }
    else if (req->op == NET_BOARD_OP_TEMP_GET)
    {
        if ((req->index == 0u) && (c->temp_count > 0u))
        {
            memcpy(c->admin.res_ref, c->temp_ref, sizeof(c->admin.res_ref));
            c->admin.res_expire = c->temp_expire;
            c->admin.res_max_uses = c->temp_max_uses;
            c->admin.res_left = (c->temp_max_uses == 0u) ? 0u : (uint8_t)c->temp_max_uses;
        }
        else
        {
            c->admin.rc = -3; /* 索引越界/不存在 → 4 */
        }
    }
    else if (req->op == NET_BOARD_OP_TEMP_DEL)
    {
        if ((c->temp_count > 0u) && (strcmp(req->ref, c->temp_ref) == 0)) { c->temp_count = 0u; }
        else { c->admin.rc = 9; } /* ref 不存在（业务状态 9）→ 4 */
    }
    else if (req->op == NET_BOARD_OP_TEMP_CLR)
    {
        c->temp_count = 0u;
    }
    if (((req->op == NET_BOARD_OP_CARD_ENROLL) || (req->op == NET_BOARD_OP_FP_ENROLL)) &&
        (c->admin.rc == 0))
    {
        /* 异步录入：先 ACCEPTED（回 WAIT），150ms 后才 FINAL（模拟真实录入等待）。 */
        c->admin.final_at_ms = c->now_ms + 150u;
    }
    else if (((req->op == NET_BOARD_OP_CARD_ENROLL) || (req->op == NET_BOARD_OP_FP_ENROLL)) &&
             (c->admin.rc != 0))
    {
        c->admin.final_at_ms = c->admin.accept_at_ms; /* 立即拒绝：无 ACCEPTED，直接 FINAL */
    }
    printf("ADMIN_SUBMIT req=%u op=%u\n", (unsigned)req->req_id, (unsigned)req->op);
    fflush(stdout);
    return 0;
}

static int op_admin_poll(void *user, net_board_admin_result_t *res)
{
    client_t *c = (client_t *)user;
    if ((c->admin.active == 0u) || (c->now_ms < c->admin.accept_at_ms))
    {
        return 0;
    }
    memset(res, 0, sizeof(*res));
    res->req_id = c->admin.req_id;
    res->op = c->admin.op;
    if (((c->admin.op == NET_BOARD_OP_CARD_ENROLL) || (c->admin.op == NET_BOARD_OP_FP_ENROLL)) &&
        (c->admin.rc == 0) && (c->admin.accepted == 0u))
    {
        c->admin.accepted = 1u;
        res->kind = NET_BOARD_RES_ACCEPTED;
        res->rc = 0;
        return 1;
    }
    if (c->now_ms < c->admin.final_at_ms)
    {
        return 0;
    }
    res->kind = NET_BOARD_RES_FINAL;
    res->rc = c->admin.rc;
    res->page = c->admin.res_page;
    memcpy(res->uid, c->admin.res_uid, sizeof(res->uid));
    res->uid_len = c->admin.res_uid_len;
    /* TEMPPW / MODE 查询结果回填（写操作或无数据为 0，net_board 按 op 解释）。 */
    res->count = c->admin.res_count;
    res->flag = c->admin.res_flag;
    res->expire_sec = c->admin.res_expire;
    res->max_uses = c->admin.res_max_uses;
    res->left = c->admin.res_left;
    memcpy(res->ref, c->admin.res_ref, sizeof(res->ref));
    c->admin.active = 0u;
    return 1;
}

static void op_admin_cancel(void *user)
{
    client_t *c = (client_t *)user;
    if (c->admin.active != 0u)
    {
        printf("ADMIN_CANCEL req=%u op=%u\n", (unsigned)c->admin.req_id, (unsigned)c->admin.op);
        fflush(stdout);
        c->admin.active = 0u;
    }
}

static int op_pw_info(void *user, uint32_t *user_id)
{
    client_t *c = (client_t *)user;
    *user_id = c->pw_bound_user;
    return 0;
}

static int op_cards_count(void *user, uint16_t *count)
{
    client_t *c = (client_t *)user;
    *count = c->cards;
    return 0;
}

static int op_fpcnt(void *user, uint16_t *count)
{
    client_t *c = (client_t *)user;
    *count = c->fps;
    return 0;
}

static int op_sync_plan(void *user, uint64_t after_id, uint32_t *count, int *conflict)
{
    client_t *c = (client_t *)user;
    uint32_t n = 0u;
    uint8_t i;
    *conflict = 0;
    for (i = 0u; i < c->event_count; i++)
    {
        if ((after_id == 0u) || (c->events[i].id > after_id))
        {
            n++;
        }
    }
    *count = n;
    return 0;
}

static int op_sync_next(void *user, uint64_t after_id, uint32_t *index_io, net_board_event_t *ev)
{
    client_t *c = (client_t *)user;
    uint32_t idx = *index_io;
    uint32_t i;
    for (i = idx; i < (uint32_t)c->event_count; i++)
    {
        if ((after_id == 0u) || (c->events[i].id > after_id))
        {
            *ev = c->events[i];
            *index_io = i + 1u;
            return 1;
        }
    }
    return 0;
}

static int op_live_poll(void *user, uint64_t after_cursor, net_board_event_t *ev)
{
    (void)user;
    (void)after_cursor;
    (void)ev;
    return 0;
}

static int op_event_reserve(void *user, uint64_t *id)
{
    client_t *c = (client_t *)user;
    c->last_event_id++;
    *id = c->last_event_id;
    return 0;
}

static int op_time_set(void *user, uint32_t unix_sec)
{
    client_t *c = (client_t *)user;
    c->time_set_flag = 1u;
    c->time_unix = unix_sec;
    printf("TIME_SET %u\n", (unsigned)unix_sec);
    fflush(stdout);
    return 0;
}

static uint64_t op_utc_ms(void *user, uint8_t *trusted)
{
    client_t *c = (client_t *)user;
    if (c->untrusted_time != 0u)
    {
        *trusted = 0u;
        return 0u;
    }
    *trusted = 1u;
    if (c->time_set_flag != 0u)
    {
        return (uint64_t)c->time_unix * 1000u;
    }
    return (uint64_t)time_cb(c) * 1000u;
}

static int op_write(void *user, const uint8_t *data, size_t len)
{
    client_t *c = (client_t *)user;
    int rc;
    if (getenv("NET_DEBUG") != NULL)
    {
        fprintf(stderr, "TX: %.*s", (int)len, (const char *)data);
        fflush(stderr);
    }
    rc = net_tls_write(&c->tls, data, len);
    if (rc > 0)
    {
        return rc;
    }
    if (rc == 0)
    {
        return 0;
    }
    return -1;
}

/* ---- main ---- */

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    int port = 0;
    const char *ca_path = NULL;
    const char *cert_path = NULL;
    const char *key_path = NULL;
    const char *server_name = NULL;
    const char *device_id = "lock-net-01";
    const char *firmware = "0.4.0-mcu";
    const char *pw_salt = NULL;
    const char *pw_hash = NULL;
    int pw_iter = 0;
    int i;
    static char ca_pem[MAX_PEM];
    static char cert_pem[MAX_PEM];
    static char key_pem[MAX_PEM];
    net_tls_cfg_t tcfg;
    net_board_ops_t bops;
    net_board_event_t *ev;
    uint64_t start;

    memset(&g, 0, sizeof(g));
    for (i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) { host = argv[++i]; }
        else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) { port = atoi(argv[++i]); }
        else if (strcmp(argv[i], "--ca") == 0 && i + 1 < argc) { ca_path = argv[++i]; }
        else if (strcmp(argv[i], "--cert") == 0 && i + 1 < argc) { cert_path = argv[++i]; }
        else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) { key_path = argv[++i]; }
        else if (strcmp(argv[i], "--server-name") == 0 && i + 1 < argc) { server_name = argv[++i]; }
        else if (strcmp(argv[i], "--device-id") == 0 && i + 1 < argc) { device_id = argv[++i]; }
        else if (strcmp(argv[i], "--firmware") == 0 && i + 1 < argc) { firmware = argv[++i]; }
        else if (strcmp(argv[i], "--untrusted-time") == 0) { g.untrusted_time = 1u; }
        else if (strcmp(argv[i], "--pw-salt") == 0 && i + 1 < argc) { pw_salt = argv[++i]; }
        else if (strcmp(argv[i], "--pw-hash") == 0 && i + 1 < argc) { pw_hash = argv[++i]; }
        else if (strcmp(argv[i], "--pw-iter") == 0 && i + 1 < argc) { pw_iter = atoi(argv[++i]); }
    }
    if ((port <= 0) || (ca_path == NULL) || (cert_path == NULL) || (key_path == NULL) ||
        (server_name == NULL) || (pw_salt == NULL) || (pw_hash == NULL) || (pw_iter <= 0))
    {
        fprintf(stderr, "missing required args\n");
        return 2;
    }
    if ((read_file(ca_path, ca_pem, sizeof(ca_pem)) != 0) ||
        (read_file(cert_path, cert_pem, sizeof(cert_pem)) != 0) ||
        (read_file(key_path, key_pem, sizeof(key_pem)) != 0))
    {
        fprintf(stderr, "cannot read cert files\n");
        return 2;
    }
    {
        uint8_t slen = 0u, hlen = 0u;
        if ((hex_to_bytes(pw_salt, g.salt, sizeof(g.salt), &slen) != 0) ||
            (hex_to_bytes(pw_hash, g.hash, sizeof(g.hash), &hlen) != 0) ||
            (slen == 0u) || (hlen != 32u))
        {
            fprintf(stderr, "bad pw hash args\n");
            return 2;
        }
        g.salt[0] = g.salt[0];
        g.auth.salt = g.salt;
        g.auth.salt_len = slen;
        g.auth.hash = g.hash;
        g.auth.hash_len = hlen;
        g.auth.iterations = (uint32_t)pw_iter;
    }

#ifdef _WIN32
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { return 2; }
    }
#endif
    {
        struct addrinfo hints;
        struct addrinfo *res = NULL;
        char portstr[16];
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        snprintf(portstr, sizeof(portstr), "%d", port);
        if (getaddrinfo(host, portstr, &hints, &res) != 0 || res == NULL)
        {
            fprintf(stderr, "getaddrinfo failed\n");
            return 2;
        }
        g.sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (g.sock == BAD_SOCK || connect(g.sock, res->ai_addr, (int)res->ai_addrlen) != 0)
        {
            fprintf(stderr, "connect failed\n");
            return 2;
        }
        freeaddrinfo(res);
#ifdef _WIN32
        {
            u_long nb = 1;
            ioctlsocket(g.sock, FIONBIO, &nb);
        }
#else
        fcntl(g.sock, F_SETFL, fcntl(g.sock, F_GETFL, 0) | O_NONBLOCK);
#endif
    }

    /* 预置 2 条事件窗口事件，用于验证 SYNC 回放顺序与形状。 */
    ev = &g.events[0];
    memset(ev, 0, sizeof(*ev));
    ev->id = 1u;
    ev->occurred_ms = 1798761600123ULL;
    ev->time_trusted = 1u;
    ev->kind = NET_BOARD_EV_UNLOCK;
    ev->method = 'R';
    ev->person_id = 7u;
    ev->uid[0] = 0x01u; ev->uid[1] = 0x02u; ev->uid[2] = 0x03u; ev->uid[3] = 0x04u;
    ev->uid_len = 4u;
    ev = &g.events[1];
    memset(ev, 0, sizeof(*ev));
    ev->id = 2u;
    ev->occurred_ms = 1798761600456ULL;
    ev->time_trusted = 0u;
    ev->kind = NET_BOARD_EV_DENY;
    ev->method = 'P';
    ev->person_id = 0u;
    g.event_count = 2u;
    g.last_event_id = 2u;

    g.base_unix = now_unix_host();
    g.time_offset_ms = now_ms_host();
    g.now_ms = 0u;
    g.cards = 2u;
    g.fps = 1u;

    memset(&bops, 0, sizeof(bops));
    bops.user = &g;
    bops.stat = op_stat;
    bops.password_verify = op_password_verify;
    bops.lockout_load = op_lockout_load;
    bops.lockout_save = op_lockout_save;
    bops.session_open = op_session_open;
    bops.session_close = op_session_close;
    bops.admin_submit = op_admin_submit;
    bops.admin_poll = op_admin_poll;
    bops.admin_cancel = op_admin_cancel;
    bops.pw_info = op_pw_info;
    bops.cards_count = op_cards_count;
    bops.fpcnt = op_fpcnt;
    bops.sync_plan = op_sync_plan;
    bops.sync_next = op_sync_next;
    bops.live_poll = op_live_poll;
    bops.event_reserve = op_event_reserve;
    bops.time_set = op_time_set;
    bops.utc_ms = op_utc_ms;
    bops.write = op_write;
    if (net_board_init(&g.board, device_id, firmware, &bops) != 0)
    {
        fprintf(stderr, "net_board_init failed\n");
        return 2;
    }

    memset(&tcfg, 0, sizeof(tcfg));
    tcfg.ca_pem = ca_pem;
    tcfg.cert_pem = cert_pem;
    tcfg.key_pem = key_pem;
    tcfg.server_name = server_name;
    tcfg.tx = tls_tx;
    tcfg.rng = rng_host;
    tcfg.time_ctx = &g;
    tcfg.time_now = time_cb;
    if (net_tls_init(&g.tls, &tcfg) != 0)
    {
        printf("STATE TLS_INIT_FAIL\n");
        fflush(stdout);
        return 3;
    }
    printf("STATE TLS_START\n");
    fflush(stdout);

    start = now_ms_host();
    for (;;)
    {
        uint8_t buf[1024];
        int n;
        uint32_t now = (uint32_t)now_ms_host();
        g.now_ms = now;

        /* 1) 从 socket 读密文喂 TLS */
        for (;;)
        {
#ifdef _WIN32
            n = recv(g.sock, (char *)buf, (int)sizeof(buf), 0);
#else
            n = (int)recv(g.sock, buf, sizeof(buf), 0);
#endif
            if (n > 0)
            {
                if (net_tls_feed(&g.tls, buf, (size_t)n) < 0)
                {
                    printf("STATE TLS_FEED_OVERFLOW\n");
                    fflush(stdout);
                    return 3;
                }
            }
            else if (n == 0)
            {
                printf("STATE PEER_CLOSED\n");
                fflush(stdout);
                return 3;
            }
            else
            {
#ifdef _WIN32
                int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK) { break; }
#else
                if (errno == EAGAIN || errno == EWOULDBLOCK) { break; }
#endif
                printf("STATE SOCK_ERR\n");
                fflush(stdout);
                return 3;
            }
        }

        /* 2) 推进 TLS 握手 */
        {
            int ts;
            if (g.tx_completed != 0u)
            {
                g.tx_completed = 0u;
                net_tls_on_tx_done(&g.tls, 1);
            }
            ts = net_tls_loop(&g.tls, now);
            if (ts != (int)g.tls_state)
            {
                g.tls_state = (uint32_t)ts;
                if (ts == NET_TLS_ESTABLISHED)
                {
                    size_t cur = 0u, max = 0u;
                    net_tls_pool_usage(&cur, &max);
                    printf("STATE TLS_ESTABLISHED pool_max=%lu pool_cur=%lu\n",
                           (unsigned long)max, (unsigned long)cur);
                    fflush(stdout);
                }
                else if (ts == NET_TLS_ERROR)
                {
                    printf("STATE TLS_ERROR %d\n", net_tls_last_error(&g.tls));
                    fflush(stdout);
                    return 3;
                }
            }
        }

        /* 3) TLS 就绪后启动 v6 会话 */
        if (net_tls_state(&g.tls) == NET_TLS_ESTABLISHED)
        {
            uint8_t plain[512];
            int pn;
            if (g.board_started == 0u)
            {
                g.board_started = 1u;
                if (net_board_connection_up(&g.board, now) != 0)
                {
                    printf("STATE BOARD_UP_FAIL\n");
                    fflush(stdout);
                    return 3;
                }
            }
            while ((pn = net_tls_read(&g.tls, plain, sizeof(plain))) > 0)
            {
                if (getenv("NET_DEBUG") != NULL)
                {
                    fprintf(stderr, "RX: %.*s", pn, (const char *)plain);
                    fflush(stderr);
                }
                net_board_feed(&g.board, plain, (size_t)pn, now);
            }
            if (pn < 0)
            {
                printf("STATE TLS_READ_ERR %d\n", net_tls_last_error(&g.tls));
                fflush(stdout);
                return 3;
            }
            net_board_loop(&g.board, now);
            if (net_board_fatal(&g.board) != 0)
            {
                printf("STATE BOARD_FATAL\n");
                fflush(stdout);
                return 3;
            }
            {
                uint32_t st = (uint32_t)(net_board_hello_done(&g.board) ? 1u : 0u) |
                              (uint32_t)(net_board_synced(&g.board) ? 2u : 0u);
                if (st != g.board_state)
                {
                    g.board_state = st;
                    if (st == 3u)
                    {
                        printf("STATE BOARD_READY\n");
                        fflush(stdout);
                    }
                }
            }
        }

        if (now_ms_host() - start > 120000u)
        {
            printf("STATE TIMEOUT\n");
            fflush(stdout);
            return 4;
        }
        {
#ifdef _WIN32
            Sleep(5);
#else
            struct timespec ts2;
            ts2.tv_sec = 0;
            ts2.tv_nsec = 5000000L;
            nanosleep(&ts2, NULL);
#endif
        }
    }
}
