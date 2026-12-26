/*
 * gen_wifi_setup_page —— 用示例占位值渲染配网页，生成可直接浏览器打开的预览 HTML。
 * 用法：gen_wifi_setup_page <输出路径>   （主机工具，仅用于生成 docs/assets/ui 预览）
 */
#include <stdio.h>
#include <string.h>
#include "wifi_setup_page.h"

static char g_buf[65536];

int main(int argc, char **argv)
{
    size_t n;
    FILE *fp;

    if (argc < 2)
    {
        fprintf(stderr, "usage: %s <out.html>\n", argv[0]);
        return 2;
    }
    n = wifi_setup_page_render(g_buf, sizeof(g_buf),
                               "7f3a9c2e5b1d4a6f8e0c2b4d6f8a0c2e", "SmartLock-A1B2", 1,
                               "上次配置成功：网关 192.168.1.100:4001");
    if (n == 0u)
    {
        fprintf(stderr, "render failed\n");
        return 1;
    }
    fp = fopen(argv[1], "wb");
    if (fp == NULL)
    {
        perror("open");
        return 1;
    }
    if (fwrite(g_buf, 1u, n, fp) != n)
    {
        fclose(fp);
        fprintf(stderr, "write failed\n");
        return 1;
    }
    fclose(fp);
    printf("wrote %s (%u bytes)\n", argv[1], (unsigned)n);
    return 0;
}