/*
 * wifi_setup_http 主机单元测试（v0.5.0 / P1 新增：配网页 HTTP 解析/表单/校验/响应头）。
 * 覆盖：GET/ POST 路由、Host/Origin/Content-Type 校验、分块/重复/缺 Content-Length/超长拒绝、
 *       表单解码一次（空格/前导零/加号/%XX）、SSID/口令/IPv4/端口边界、keep 拒收 ssid、cancel、响应头。
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "wifi_setup_http.h"

static unsigned g_checks = 0u;
static unsigned g_failed = 0u;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* 完整喂入并解析；返回 parse/feed 的状态码（0 成功）。 */
static int run_req(const char *raw, wshp_request_t *out)
{
    wifi_setup_http_t http;
    int r;
    wifi_setup_http_init(&http, NULL, NULL);
    r = wifi_setup_http_feed(&http, (const uint8_t *)raw, strlen(raw), 1000u);
    if (r < 0) { return http.parser.status; }
    if (r == 0) { return -2; }   /* 未接收完整 */
    return wifi_setup_http_parse(&http, out);
}

static void test_get_ok(void)
{
    wshp_request_t req;
    CHECK(run_req("GET / HTTP/1.1\r\nHost: 192.168.4.1\r\n\r\n", &req) == 0);
    CHECK(req.method == WSHP_METHOD_GET);
    CHECK(strcmp(req.path, "/") == 0);
}

static void test_get_host_rules(void)
{
    wshp_request_t req;
    /* 缺 Host */
    CHECK(run_req("GET / HTTP/1.1\r\n\r\n", &req) == 400);
    /* Host 非 192.168.4.1 */
    CHECK(run_req("GET / HTTP/1.1\r\nHost: 10.0.0.1\r\n\r\n", &req) == 400);
    /* Host 带 :80 允许 */
    CHECK(run_req("GET / HTTP/1.1\r\nHost: 192.168.4.1:80\r\n\r\n", &req) == 0);
    /* 非法路径 */
    CHECK(run_req("GET /x HTTP/1.1\r\nHost: 192.168.4.1\r\n\r\n", &req) == 400);
}

static void test_origin_rules(void)
{
    wshp_request_t req;
    CHECK(run_req("GET / HTTP/1.1\r\nHost: 192.168.4.1\r\nOrigin: http://192.168.4.1\r\n\r\n", &req) == 0);
    CHECK(run_req("GET / HTTP/1.1\r\nHost: 192.168.4.1\r\nOrigin: http://evil.example\r\n\r\n", &req) == 400);
}

static void test_post_replace_ok(void)
{
    wshp_request_t req;
    const char *body = "token=abc123&mode=replace&host=192.168.4.1&port=4001&ssid=MyWiFi&password=password123";
    char raw[1024];
    snprintf(raw, sizeof(raw),
             "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(body), body);
    CHECK(run_req(raw, &req) == 0);
    CHECK(req.method == WSHP_METHOD_POST);
    CHECK(req.has_token && strcmp(req.token, "abc123") == 0);
    CHECK(req.has_mode && strcmp(req.mode, "replace") == 0);
    CHECK(req.has_gw_host && strcmp(req.gw_host, "192.168.4.1") == 0);
    CHECK(req.has_port && strcmp(req.port_str, "4001") == 0);
    CHECK(req.has_ssid && strcmp(req.ssid, "MyWiFi") == 0);
    CHECK(req.has_password && strcmp(req.password, "password123") == 0);
}

static void test_post_missing_cl(void)
{
    wshp_request_t req;
    const char *body = "token=abc&mode=keep&host=192.168.4.1&port=4001";
    char raw[1024];
    snprintf(raw, sizeof(raw),
             "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\n\r\n%s", body);
    CHECK(run_req(raw, &req) == 400);
}

static void test_post_chunked_rejected(void)
{
    wshp_request_t req;
    CHECK(run_req("POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
                  "Transfer-Encoding: chunked\r\nContent-Type: application/x-www-form-urlencoded\r\n\r\n",
                  &req) == 400);
}

static void test_post_dup_cl_rejected(void)
{
    wshp_request_t req;
    CHECK(run_req("POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
                  "Content-Length: 5\r\nContent-Length: 5\r\n"
                  "Content-Type: application/x-www-form-urlencoded\r\n\r\nabcde",
                  &req) == 400);
}

static void test_bad_content_type(void)
{
    wshp_request_t req;
    const char *body = "token=abc&mode=keep&host=192.168.4.1&port=4001";
    char raw[1024];
    snprintf(raw, sizeof(raw),
             "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: text/plain\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(body), body);
    CHECK(run_req(raw, &req) == 400);
}


static void test_head_too_large2(void)
{
    wifi_setup_http_t http;
    char chunk[32];
    int i;
    int r = 0;
    memset(chunk, 'X', sizeof(chunk));
    wifi_setup_http_init(&http, NULL, NULL);
    for (i = 0; i < 2000; i++)
    {
        r = wifi_setup_http_feed(&http, (const uint8_t *)chunk, sizeof(chunk), 1000u + (uint32_t)i);
        if (r < 0) { break; }
    }
    CHECK(r == -1 && http.parser.status == 413);
}

static void test_body_too_large(void)
{
    wshp_request_t req;
    char raw[1200];
    snprintf(raw, sizeof(raw),
             "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 800\r\n\r\n");
    CHECK(run_req(raw, &req) == 413);
}

static void test_form_decode_once_and_leading_zero(void)
{
    wshp_request_t req;
    /* ssid 值 "My%20WiFi" 解码为 "My WiFi"；端口 "04001" 前导零应被端口校验拒绝；
       token 值 "a%2520b" 只解码一次得到 "a%20b"。用 keep 模式专测 token 解码与 ssid 拒绝 */
    const char *body = "token=a%2520b&mode=replace&host=192.168.4.1&port=4001&ssid=My%20WiFi&password=password123";
    char raw[1024];
    snprintf(raw, sizeof(raw),
             "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(body), body);
    CHECK(run_req(raw, &req) == 0);
    CHECK(strcmp(req.token, "a%20b") == 0);       /* 只解码一次 */
    CHECK(strcmp(req.ssid, "My WiFi") == 0);      /* %20 -> 空格 */
}

static void test_leading_zero_values_preserved(void)
{
    wshp_request_t req;
    const char *body = "token=00ff&mode=replace&host=192.168.4.1&port=4001&ssid=0123net&password=password123";
    char raw[1024];
    snprintf(raw, sizeof(raw),
             "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(body), body);
    CHECK(run_req(raw, &req) == 0);
    CHECK(strcmp(req.token, "00ff") == 0);        /* 前导零保留 */
    CHECK(strcmp(req.ssid, "0123net") == 0);
}

static void test_plus_and_percent(void)
{
    wshp_request_t req;
    /* 值 "a+b" -> "a b"；"c%2Bd" -> "c+d" */
    const char *body = "token=a+b&mode=replace&host=192.168.4.1&port=4001&ssid=c%2Bdnet&password=password123";
    char raw[1024];
    snprintf(raw, sizeof(raw),
             "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(body), body);
    CHECK(run_req(raw, &req) == 0);
    CHECK(strcmp(req.token, "a b") == 0);
    CHECK(strcmp(req.ssid, "c+dnet") == 0);
}

static int build_configure(char *raw, size_t cap, const char *fields)
{
    return snprintf(raw, cap,
                    "POST /configure HTTP/1.1\r\nHost: 192.168.4.1\r\n"
                    "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\n%s",
                    (unsigned)strlen(fields), fields);
}

static void test_keep_rejects_ssid(void)
{
    wshp_request_t req;
    char raw[1024];
    build_configure(raw, sizeof(raw),
                    "token=abc&mode=keep&host=192.168.4.1&port=4001&ssid=X");
    CHECK(run_req(raw, &req) == 400);
    build_configure(raw, sizeof(raw),
                    "token=abc&mode=keep&host=192.168.4.1&port=4001&password=password123");
    CHECK(run_req(raw, &req) == 400);
    /* 纯 keep 合法 */
    build_configure(raw, sizeof(raw), "token=abc&mode=keep&host=192.168.4.1&port=4001");
    CHECK(run_req(raw, &req) == 0);
}

static void test_replace_field_requirements(void)
{
    wshp_request_t req;
    char raw[1024];
    /* replace 缺 ssid */
    build_configure(raw, sizeof(raw), "token=abc&mode=replace&host=192.168.4.1&port=4001&password=password123");
    CHECK(run_req(raw, &req) == 400);
    /* replace 缺 password */
    build_configure(raw, sizeof(raw), "token=abc&mode=replace&host=192.168.4.1&port=4001&ssid=ok");
    CHECK(run_req(raw, &req) == 400);
    /* 缺 token */
    build_configure(raw, sizeof(raw), "mode=keep&host=192.168.4.1&port=4001");
    CHECK(run_req(raw, &req) == 400);
    /* mode 非法 */
    build_configure(raw, sizeof(raw), "token=abc&mode=xxx&host=192.168.4.1&port=4001");
    CHECK(run_req(raw, &req) == 400);
    /* 未知字段 */
    build_configure(raw, sizeof(raw), "token=abc&mode=keep&host=192.168.4.1&port=4001&evil=1");
    CHECK(run_req(raw, &req) == 400);
    /* 重复字段 */
    build_configure(raw, sizeof(raw), "token=abc&token=def&mode=keep&host=192.168.4.1&port=4001");
    CHECK(run_req(raw, &req) == 400);
}

static void test_ipv4_and_port_edges(void)
{
    wshp_request_t req;
    char raw[1024];
    const char *bad_ips[] = {"0.0.0.0", "127.0.0.1", "224.0.0.1", "255.255.255.255",
                             "192.168.01.1", "1.2.3", "1.2.3.4.5", "256.1.1.1"};
    unsigned i;
    for (i = 0u; i < sizeof(bad_ips) / sizeof(bad_ips[0]); i++)
    {
        char fields[160];
        snprintf(fields, sizeof(fields), "token=abc&mode=keep&host=%s&port=4001", bad_ips[i]);
        build_configure(raw, sizeof(raw), fields);
        CHECK(run_req(raw, &req) == 400);
    }
    /* 合法单播 */
    build_configure(raw, sizeof(raw), "token=abc&mode=keep&host=10.1.2.3&port=4001");
    CHECK(run_req(raw, &req) == 0);
    /* 端口边界 */
    {
        const char *bad_ports[] = {"0", "65536", "04001", "abc", "123456"};
        for (i = 0u; i < sizeof(bad_ports) / sizeof(bad_ports[0]); i++)
        {
            char fields[160];
            snprintf(fields, sizeof(fields), "token=abc&mode=keep&host=192.168.4.1&port=%s", bad_ports[i]);
            build_configure(raw, sizeof(raw), fields);
            CHECK(run_req(raw, &req) == 400);
        }
    }
    build_configure(raw, sizeof(raw), "token=abc&mode=keep&host=192.168.4.1&port=65535");
    CHECK(run_req(raw, &req) == 0);
}

static void test_ssid_password_validation_direct(void)
{
    char long33[40];
    memset(long33, 'a', 33);
    long33[33] = '\0';
    CHECK(wifi_setup_http_validate_ssid("ok") == 0);
    CHECK(wifi_setup_http_validate_ssid("") != 0);
    CHECK(wifi_setup_http_validate_ssid(long33) != 0);
    CHECK(wifi_setup_http_validate_ssid("bad\ttab") != 0);
    /* UTF-8 中文 SSID（6 字节） */
    CHECK(wifi_setup_http_validate_ssid("\xE6\xB5\x8B\xE8\xAF\x95") == 0);
    /* 非法 UTF-8 续字节 */
    CHECK(wifi_setup_http_validate_ssid("\xE6\x28\xA1") != 0);

    CHECK(wifi_setup_http_validate_password("12345678") == 0);
    CHECK(wifi_setup_http_validate_password("1234567") != 0);      /* 7 位太短 */
    CHECK(wifi_setup_http_validate_password("12345678\ttab") != 0); /* 含控制/不可打印 */
    {
        char pw63[80];
        char pw64[80];
        memset(pw63, 'x', 63); pw63[63] = '\0';
        memset(pw64, 'y', 64); pw64[64] = '\0';
        CHECK(wifi_setup_http_validate_password(pw63) == 0);
        CHECK(wifi_setup_http_validate_password(pw64) != 0);
    }
}

static void test_cancel(void)
{
    wshp_request_t req;
    char raw[512];
    int n;
    n = snprintf(raw, sizeof(raw),
                 "POST /cancel HTTP/1.1\r\nHost: 192.168.4.1\r\n"
                 "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\ntoken=abc",
                 9u);
    CHECK(n > 0);
    CHECK(run_req(raw, &req) == 0);
    CHECK(req.method == WSHP_METHOD_POST && strcmp(req.path, "/cancel") == 0);
    /* cancel 带额外字段 -> 400 */
    n = snprintf(raw, sizeof(raw),
                 "POST /cancel HTTP/1.1\r\nHost: 192.168.4.1\r\n"
                 "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n\r\ntoken=abc&mode=keep",
                 19u);
    CHECK(n > 0);
    CHECK(run_req(raw, &req) == 400);
    /* cancel 缺 token -> 400 */
    n = snprintf(raw, sizeof(raw),
                 "POST /cancel HTTP/1.1\r\nHost: 192.168.4.1\r\n"
                 "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 0\r\n\r\n");
    CHECK(n > 0);
    CHECK(run_req(raw, &req) == 400);
}

static void test_incremental_feed(void)
{
    wifi_setup_http_t http;
    wshp_request_t req;
    const char *raw = "GET / HTTP/1.1\r\nHost: 192.168.4.1\r\n\r\n";
    size_t len = strlen(raw);
    size_t i;
    int last = 0;
    wifi_setup_http_init(&http, NULL, NULL);
    for (i = 0u; i < len; i++)
    {
        last = wifi_setup_http_feed(&http, (const uint8_t *)&raw[i], 1u, 1000u + (uint32_t)i);
        if (i + 1u < len) { CHECK(last == 0); }
    }
    CHECK(last == 1);
    CHECK(wifi_setup_http_parse(&http, &req) == 0);
    CHECK(req.method == WSHP_METHOD_GET);
}

static void test_response_head(void)
{
    char buf[256];
    size_t n = wifi_setup_http_build_head(buf, sizeof(buf), 200, "text/html; charset=utf-8", 123u);
    CHECK(n > 0u);
    CHECK(strstr(buf, "HTTP/1.1 200 OK\r\n") != NULL);
    CHECK(strstr(buf, "Content-Type: text/html; charset=utf-8\r\n") != NULL);
    CHECK(strstr(buf, "Content-Length: 123\r\n") != NULL);
    CHECK(strstr(buf, "Cache-Control: no-store\r\n") != NULL);
    CHECK(strstr(buf, "Connection: close\r\n") != NULL);
    CHECK(strcmp(wifi_setup_http_reason(202), "Accepted") == 0);
    CHECK(strcmp(wifi_setup_http_reason(409), "Conflict") == 0);
}

int main(void)
{
    test_get_ok();
    test_get_host_rules();
    test_origin_rules();
    test_post_replace_ok();
    test_post_missing_cl();
    test_post_chunked_rejected();
    test_post_dup_cl_rejected();
    test_bad_content_type();
    test_head_too_large2();
    test_body_too_large();
    test_form_decode_once_and_leading_zero();
    test_leading_zero_values_preserved();
    test_plus_and_percent();
    test_keep_rejects_ssid();
    test_replace_field_requirements();
    test_ipv4_and_port_edges();
    test_ssid_password_validation_direct();
    test_cancel();
    test_incremental_feed();
    test_response_head();

    if (g_failed != 0u)
    {
        fprintf(stderr, "wifi_setup_http: %u/%u checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("wifi_setup_http: %u checks passed\n", g_checks);
    return 0;
}