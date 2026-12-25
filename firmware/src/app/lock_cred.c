#if defined(LOCK_INTEG) || defined(LOCK_CRED_HOST_TEST)
/*
 * 本地凭据比对实现（纯 C）。说明见 lock_cred.h。
 *
 * ===== 如何修改默认 PIN =====
 *   改下面的 s_default_pin[LOCK_PIN_LEN]：每个元素是一位 0..9（不是 ASCII 字符）。
 *   例：想改成 654321 → {6,5,4,3,2,1}。改后必须同步 docs/05 演示说明并重跑
 *   test_lock_cred。禁止在串口/日志中回显 PIN 明文。
 *
 * ===== 如何批量增加 / 删除已登记 RFID 卡 =====
 *   每张卡在 s_cards[][LOCK_CARD_UID_LEN] 里占一行，按 log 里 uid=XXXXXXXX 的字节顺序填，
 *   例如读卡日志 uid=936A6516 → {0x93,0x6A,0x65,0x16}。
 *   增加：在数组末尾加一行；删除：删掉对应整行。LOCK_CARD_COUNT 用 sizeof 自动推导，
 *   增删行无需手改计数。仅支持 4 字节 UID；7/10 字节级联卡本版不支持（匹配一律拒绝）。
 */
#include <stddef.h>
#include "lock_cred.h"

/* 演示默认 PIN "123456"（6 位，保留前导零语义）。改法见文件顶部注释。 */
static const uint8_t s_default_pin[LOCK_PIN_LEN] = { 1u, 2u, 3u, 4u, 5u, 6u };

/* 已登记卡 UID 白名单（4 字节）；来自 2026-12-25 现场读到的四张卡。批量增删见顶部注释。 */
static const uint8_t s_cards[][LOCK_CARD_UID_LEN] =
{
    { 0x93u, 0x6Au, 0x65u, 0x16u }, /* A: uid=936A6516 */
    { 0x53u, 0x3Au, 0x58u, 0x16u }, /* B: uid=533A5816 */
    { 0x43u, 0x1Fu, 0x64u, 0x16u }, /* C: uid=431F6416 */
    { 0x43u, 0xC0u, 0x56u, 0x16u }  /* D: uid=43C05616 */
};

#define LOCK_CARD_COUNT ((uint32_t)(sizeof(s_cards) / sizeof(s_cards[0])))

int lock_cred_pin_match(const uint8_t *digits, uint8_t len)
{
    uint8_t i;

    if ((digits == NULL) || (len != (uint8_t)LOCK_PIN_LEN))
    {
        return 0;
    }
    for (i = 0u; i < (uint8_t)LOCK_PIN_LEN; i++)
    {
        if (digits[i] != s_default_pin[i])
        {
            return 0;
        }
    }
    return 1;
}

int lock_cred_card_match(const uint8_t *uid, uint8_t uid_len)
{
    uint32_t c;
    uint8_t i;

    if ((uid == NULL) || (uid_len != (uint8_t)LOCK_CARD_UID_LEN))
    {
        return 0;
    }
    for (c = 0u; c < LOCK_CARD_COUNT; c++)
    {
        int match = 1;

        for (i = 0u; i < (uint8_t)LOCK_CARD_UID_LEN; i++)
        {
            if (uid[i] != s_cards[c][i])
            {
                match = 0;
                break;
            }
        }
        if (match != 0)
        {
            return 1;
        }
    }
    return 0;
}

const char *lock_cred_pin_hint(void)
{
    return "PIN=6 digits (default see docs)";
}
#endif
