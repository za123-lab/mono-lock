#ifndef LOCK_PROTOCOL_H
#define LOCK_PROTOCOL_H

#include <stdint.h>

/* v6 logical limits. Never serialize C structure layout directly. */
#define LOCK_PROTOCOL_VERSION 6u
#define LOCK_RECORD_BYTES 2048u
#define LOCK_RECORD_RS 0x1eu
#define LOCK_RECORD_LF 0x0au
#define LOCK_USER_NONE UINT32_C(0) /* internal only, JSON null on wire */
#define LOCK_USER_NAME_BYTES 96u   /* 24 Unicode scalars, excluding terminator */
#define LOCK_ADMIN_MAX_BYTES 256u  /* 64 Unicode scalars, excluding terminator */
#define LOCK_UID_MAX_BYTES 10u
#define LOCK_CARD_BATCH 32u
#define LOCK_FP_BATCH 20u
#define LOCK_SEQUENCE_MAX UINT64_C(9007199254740991)

typedef uint32_t lock_user_id_t;
typedef uint64_t lock_sequence_t;
typedef uint64_t lock_timestamp_ms_t;

#endif
