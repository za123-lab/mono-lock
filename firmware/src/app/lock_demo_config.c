#if defined(LOCK_INTEG) || defined(LOCK_CRED_HOST_TEST)
/*
 * 演示初始凭据配置实现（纯 C）。说明见 lock_demo_config.h。
 *
 * 本文件是整机演示的「出厂初始凭据」，与业务裁决解耦：
 *   - lock_cred.c 只做比对，不在其中硬编码 PIN/卡；未接入动态凭据时由本文件提供演示值。
 *   - 02 组动态凭据接入后，运行时凭据表会覆盖本配置；本配置仅作为冷启动/复位回落值。
 *
 * ===== 如何修改默认 PIN =====
 *   改 s_demo_pins 里的一行：每个元素是一位 0..9（不是 ASCII 字符）。
 *   例：想改成 654321 -> { 6u, 5u, 4u, 3u, 2u, 1u }。
 *   改后必须同步 docs/05 演示说明并重跑 test_lock_cred。禁止在串口/日志回显 PIN 明文。
 *
 * ===== 如何批量增加 / 删除已登记 RFID 卡 =====
 *   每张卡在 s_demo_cards[][LOCK_CARD_UID_LEN] 里占一行，按串口日志 uid=XXXXXXXX 的字节顺序填，
 *   例：读卡日志 uid=936A6516 -> { 0x93u, 0x6Au, 0x65u, 0x16u }。
 *   增加：在数组末尾加一行；删除：删掉对应整行。
 *   DEMO_CARD_COUNT / DEMO_PIN_COUNT 用 sizeof 自动推导，增删行无需手改计数。
 *   仅支持 4 字节 UID；7/10 字节级联卡本版不支持（匹配一律拒绝）。
 *   行数受 LOCK_CRED_MAX_PINS / LOCK_CRED_MAX_CARDS 上限约束；超出部分在下方加载时按上限截断。
 */
#include <stddef.h>
#include "lock_demo_config.h"

/* 演示默认 PIN "123456"（6 位，保留前导零语义）。改法见文件顶部注释。 */
static const uint8_t s_demo_pins[][LOCK_PIN_LEN] =
{
    { 1u, 2u, 3u, 4u, 5u, 6u } /* 默认 PIN */
};

/* 已登记卡 UID 白名单（4 字节）；来自 2026-12-25 现场读到的四张卡。批量增删见顶部注释。 */
static const uint8_t s_demo_cards[][LOCK_CARD_UID_LEN] =
{
    { 0x93u, 0x6Au, 0x65u, 0x16u }, /* A: uid=936A6516 */
    { 0x53u, 0x3Au, 0x58u, 0x16u }, /* B: uid=533A5816 */
    { 0x43u, 0x1Fu, 0x64u, 0x16u }, /* C: uid=431F6416 */
    { 0x43u, 0xC0u, 0x56u, 0x16u }  /* D: uid=43C05616 */
};

#define DEMO_PIN_COUNT  ((uint8_t)(sizeof(s_demo_pins) / sizeof(s_demo_pins[0])))
#define DEMO_CARD_COUNT ((uint8_t)(sizeof(s_demo_cards) / sizeof(s_demo_cards[0])))

void lock_demo_config_load(lock_cred_table_t *t)
{
    uint8_t i;
    uint8_t j;
    uint8_t n;

    if (t == NULL)
    {
        return;
    }
    lock_cred_table_init_empty(t);

    n = DEMO_PIN_COUNT;
    if (n > (uint8_t)LOCK_CRED_MAX_PINS) { n = (uint8_t)LOCK_CRED_MAX_PINS; }
    for (i = 0u; i < n; i++)
    {
        for (j = 0u; j < (uint8_t)LOCK_PIN_LEN; j++)
        {
            t->pins[i].digits[j] = s_demo_pins[i][j];
        }
        t->pins[i].len = (uint8_t)LOCK_PIN_DEFAULT_LEN;
        t->pins[i].valid = 1u;
    }
    t->pin_count = n;

    n = DEMO_CARD_COUNT;
    if (n > (uint8_t)LOCK_CRED_MAX_CARDS) { n = (uint8_t)LOCK_CRED_MAX_CARDS; }
    for (i = 0u; i < n; i++)
    {
        for (j = 0u; j < (uint8_t)LOCK_CARD_UID_LEN; j++)
        {
            t->cards[i].uid[j] = s_demo_cards[i][j];
        }
        t->cards[i].valid = 1u;
    }
    t->card_count = n;
}
#endif
