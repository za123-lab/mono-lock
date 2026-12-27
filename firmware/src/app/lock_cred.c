#if defined(LOCK_INTEG) || defined(LOCK_CRED_HOST_TEST)
/*
 * 本地凭据比对与运行时凭据表实现（纯 C）。说明见 lock_cred.h。
 *
 * 演示初始 PIN / 卡已隔离到 lock_demo_config.c（批量增删说明也在那里）。
 * 02 组可在运行时用 lock_cred_set_table() 注入动态凭据表覆盖演示配置，
 * 传 NULL 则回落演示初始配置。匹配只遍历当前生效表，不访问硬件与持久化。
 */
#include <stddef.h>
#include <string.h>
#include "lock_cred.h"
#include "lock_demo_config.h"

static lock_cred_table_t s_table;   /* 当前生效凭据表 */
static uint8_t           s_loaded;  /* 0=尚未加载（或清除注入后待回落演示配置） */

static void cred_ensure_loaded(void)
{
    if (s_loaded == 0u)
    {
        lock_cred_table_from_demo(&s_table);
        s_loaded = 1u;
    }
}

void lock_cred_table_init_empty(lock_cred_table_t *t)
{
    if (t == NULL)
    {
        return;
    }
    memset(t, 0, sizeof(*t));
}

void lock_cred_table_from_demo(lock_cred_table_t *t)
{
    if (t == NULL)
    {
        return;
    }
    lock_demo_config_load(t);
}

void lock_cred_set_table(const lock_cred_table_t *t)
{
    if (t == NULL)
    {
        s_loaded = 0u; /* 清除注入：下次比对回落到演示初始配置 */
        return;
    }
    s_table = *t;
    s_loaded = 1u;
}

const lock_cred_table_t *lock_cred_get_table(void)
{
    cred_ensure_loaded();
    return &s_table;
}

int lock_cred_pin_match(const uint8_t *digits, uint8_t len)
{
    uint8_t i;
    uint8_t j;
    uint8_t n;

    if ((digits == NULL) || (len < (uint8_t)LOCK_PIN_MIN_LEN) ||
        (len > (uint8_t)LOCK_PIN_MAX_LEN))
    {
        return 0;
    }
    cred_ensure_loaded();
    n = s_table.pin_count;
    if (n > (uint8_t)LOCK_CRED_MAX_PINS)
    {
        n = (uint8_t)LOCK_CRED_MAX_PINS;
    }
    for (i = 0u; i < n; i++)
    {
        const lock_cred_pin_entry_t *e = &s_table.pins[i];
        int match = 1;

        if (e->valid == 0u)
        {
            continue;
        }
        if ((e->len < (uint8_t)LOCK_PIN_MIN_LEN) ||
            (e->len > (uint8_t)LOCK_PIN_MAX_LEN) ||
            (e->len != len))
        {
            continue;
        }
        for (j = 0u; j < len; j++)
        {
            if (digits[j] != e->digits[j])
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

int lock_cred_card_match(const uint8_t *uid, uint8_t uid_len)
{
    uint8_t i;
    uint8_t j;
    uint8_t n;

    if ((uid == NULL) || (uid_len != (uint8_t)LOCK_CARD_UID_LEN))
    {
        return 0;
    }
    cred_ensure_loaded();
    n = s_table.card_count;
    if (n > (uint8_t)LOCK_CRED_MAX_CARDS)
    {
        n = (uint8_t)LOCK_CRED_MAX_CARDS;
    }
    for (i = 0u; i < n; i++)
    {
        int match = 1;

        if (s_table.cards[i].valid == 0u)
        {
            continue;
        }
        for (j = 0u; j < (uint8_t)LOCK_CARD_UID_LEN; j++)
        {
            if (uid[j] != s_table.cards[i].uid[j])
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
    return "PIN=6..12 digits (default 6, see docs)";
}
#endif

