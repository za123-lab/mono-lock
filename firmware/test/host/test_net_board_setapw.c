/*
 * test_net_board_setapw.c — net_board.c 管理员改密口令策略白盒单测。
 *
 * 通过 #include 真实 net_board.c 访问 static admin_password_valid（docs/04 §3：15～64 个
 * Unicode 码点，允许空格但拒绝纯空白/控制符/无效 UTF-8；按码点计数，不按字节截断）。
 * net_board.c 纯 C，无 mbedtls/HAL/RTOS 依赖。
 */
#include <stdio.h>
#include <string.h>

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "../../src/app/net_board.c"

static int g_checks;
static int g_failures;

#define CHECK(c) do { \
    g_checks++; \
    if (!(c)) { g_failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
} while (0)

int main(void)
{
    /* 下限 15 个 ASCII：通过；14 个：拒绝（不隐式对齐/补位）。 */
    CHECK(admin_password_valid("123456789012345", 15) == 1);
    CHECK(admin_password_valid("12345678901234", 14) == 0);

    /* 上限 64 通过；65 拒绝。 */
    {
        char b[66];
        memset(b, 'a', 65);
        b[65] = '\0';
        CHECK(admin_password_valid(b, 64) == 1);
        CHECK(admin_password_valid(b, 65) == 0);
    }

    /* 纯空白（15 个空格）拒绝；含空格但非全空白通过。 */
    CHECK(admin_password_valid("               ", 15) == 0);
    CHECK(admin_password_valid("abcde abcde abcde", 17) == 1);

    /* 控制符拒绝。 */
    CHECK(admin_password_valid("abcdefghijklm\nop", 16) == 0);
    CHECK(admin_password_valid("abcdefghijklm\top", 16) == 0);

    /* UTF-8 按码点计数：15 个 3 字节汉字（45 字节）=15 码点通过；14 个=14 码点拒绝。 */
    {
        char b[64];
        int i;
        for (i = 0; i < 15; i++)
        {
            b[i * 3] = (char)0xE4; b[i * 3 + 1] = (char)0xB8; b[i * 3 + 2] = (char)0xAD;
        }
        b[45] = '\0';
        CHECK(admin_password_valid(b, 45) == 1);
        b[42] = '\0';
        CHECK(admin_password_valid(b, 42) == 0);
    }

    /* 非法 UTF-8 起始字节（0x80 续字节出现在首）拒绝。 */
    {
        char b[20];
        memset(b, 'a', 15);
        b[15] = (char)0x80;
        b[16] = '\0';
        CHECK(admin_password_valid(b, 16) == 0);
    }

    /* 空/长度 0 拒绝。 */
    CHECK(admin_password_valid(NULL, 0) == 0);
    CHECK(admin_password_valid("", 0) == 0);

    printf("test_net_board_setapw: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}