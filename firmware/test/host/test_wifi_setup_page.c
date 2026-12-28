/*
 * wifi_setup_page 主机单元测试（v0.5.0 / P1 新增：内嵌配网页面渲染）。
 * 验证占位符替换、无残留占位符、关键控件与默认值存在、has_config 两种取值注入。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "wifi_setup_page.h"

static unsigned g_checks = 0u;
static unsigned g_failed = 0u;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static char g_buf[65536];

int main(void)
{
    size_t n;

    /* has_config=1 */
    n = wifi_setup_page_render(g_buf, sizeof(g_buf),
                               "7f3a9c2e5b1d4a6f8e0c2b4d6f8a0c2e", "SmartLock-A1B2", 1,
                               "上次配置成功：网关 192.168.1.100:4001");
    CHECK(n > 0u);
    CHECK(strstr(g_buf, "{{") == NULL);                       /* 无残留占位符 */
    CHECK(strstr(g_buf, "7f3a9c2e5b1d4a6f8e0c2b4d6f8a0c2e") != NULL);  /* token 注入 */
    CHECK(strstr(g_buf, "SmartLock-A1B2") != NULL);           /* AP SSID 注入 */
    CHECK(strstr(g_buf, "(1===1)") != NULL);                  /* HAS_CONFIG=1 注入 JS */
    CHECK(strstr(g_buf, "上次配置成功") != NULL);             /* last_result 注入 */
    /* 关键控件与默认值 */
    CHECK(strstr(g_buf, "id='ssid'") != NULL);
    CHECK(strstr(g_buf, "id='password'") != NULL);
    CHECK(strstr(g_buf, "id='host'") != NULL);
    CHECK(strstr(g_buf, "id='port'") != NULL && strstr(g_buf, "value='4001'") != NULL);
    CHECK(strstr(g_buf, "id='keepMode'") != NULL);            /* 保留原 WiFi 模式 */
    CHECK(strstr(g_buf, "保存并连接") != NULL);
    CHECK(strstr(g_buf, "取消配网") != NULL);
    CHECK(strstr(g_buf, "/configure") != NULL && strstr(g_buf, "/cancel") != NULL);
    CHECK(strstr(g_buf, "<svg") != NULL);                     /* 内嵌 SVG 图标 */

    /* has_config=0，last_result 空 */
    n = wifi_setup_page_render(g_buf, sizeof(g_buf), "deadbeef", "SmartLock-ZZZZ", 0, NULL);
    CHECK(n > 0u);
    CHECK(strstr(g_buf, "(0===1)") != NULL);
    CHECK(strstr(g_buf, "deadbeef") != NULL);
    CHECK(strstr(g_buf, "{{") == NULL);

    /* 缓冲过小 -> 返回 0（不写坏） */
    CHECK(wifi_setup_page_render(g_buf, 8u, "t", "a", 0, NULL) == 0u);

    /* 流式渲染：按任意块大小分片拼接，必须与整页渲染逐字节一致（含占位值内切分） */
    {
        static char s_ref[65536];
        static char s_out[65536];
        static const char *const s_tok = "7f3a9c2e5b1d4a6f8e0c2b4d6f8a0c2e";
        size_t ref_len;
        size_t off;
        size_t total;
        static const size_t chunks[3] = {1024u, 257u, 37u};
        unsigned ci;

        ref_len = wifi_setup_page_render(s_ref, sizeof(s_ref), s_tok, "SmartLock-A1B2", 1,
                                         "上次配置成功：网关 192.168.1.100:4001");
        CHECK(ref_len > 0u);
        total = wifi_setup_page_length(s_tok, "SmartLock-A1B2", 1,
                                       "上次配置成功：网关 192.168.1.100:4001");
        CHECK(total == ref_len);
        for (ci = 0u; ci < 3u; ci++)
        {
            size_t csz = chunks[ci];
            size_t out_len = 0u;
            off = 0u;
            while (off < total)
            {
                size_t got = wifi_setup_page_render_range(&s_out[out_len], csz, off, s_tok,
                                                          "SmartLock-A1B2", 1,
                                                          "上次配置成功：网关 192.168.1.100:4001");
                CHECK(got > 0u && got <= csz);
                if (got == 0u) { break; }
                out_len += got;
                off += got;
            }
            CHECK(out_len == ref_len);
            CHECK(out_len == ref_len && memcmp(s_out, s_ref, ref_len) == 0);
        }
        /* 指定偏移切片与整页对应区间一致；越界偏移返回 0 */
        memset(s_out, 0, 64u);
        CHECK(wifi_setup_page_render_range(s_out, 64u, 5000u, s_tok, "SmartLock-A1B2", 1,
                                           "上次配置成功：网关 192.168.1.100:4001") == 64u);
        CHECK(memcmp(s_out, &s_ref[5000], 64u) == 0);
        CHECK(wifi_setup_page_render_range(s_out, 64u, ref_len, s_tok, "SmartLock-A1B2", 1,
                                           "上次配置成功：网关 192.168.1.100:4001") == 0u);
        CHECK(wifi_setup_page_render_range(s_out, 64u, ref_len + 10u, s_tok, "SmartLock-A1B2", 1,
                                           "上次配置成功：网关 192.168.1.100:4001") == 0u);
    }

    if (g_failed != 0u)
    {
        fprintf(stderr, "wifi_setup_page: %u/%u checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("wifi_setup_page: %u checks passed\n", g_checks);
    return 0;
}