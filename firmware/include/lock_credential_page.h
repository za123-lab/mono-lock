#ifndef LOCK_CREDENTIAL_PAGE_H
#define LOCK_CREDENTIAL_PAGE_H
#include <stdint.h>

#define LOCK_CARD_BATCH 32u
#define LOCK_FP_BATCH 20u

/* Only public management fields. cursor = -1 means first page. */
typedef struct
{
    uint32_t user_id;
    uint16_t page;
    uint8_t uid[10];
    uint8_t uid_len;
} lock_credential_item_t;

typedef struct
{
    uint8_t count;
    lock_credential_item_t items[LOCK_CARD_BATCH];
} lock_credential_page_t;
#endif
