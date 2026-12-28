#if defined(LOCK_INTEG) || defined(LOCK_EVENT_WINDOW_HOST_TEST)
/*
 * lock_event_window.c —— 设备端有限容量离线认证事件窗口实现。
 *
 * 纯 C、无动态分配、无 HAL/RTOS 依赖；全部状态在调用方提供的
 * lock_event_window_t 中（典型为单一静态实例）。
 * 本轮整改：统一数字 personId 传输、严格校验事件类型/结果/时间可信度、
 * 4/7/10 字节 UID 不截断、64 位事件号与重启高水位恢复、与 01/02 类型对齐。
 */
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

#include "lock_event_window.h"

/* 编译期容量/布局核对（C89 兼容写法，ARMCC 5 与 gcc 均可接受）。 */
typedef char lock_event_struct_fits_budget[(sizeof(lock_event_t) <= 40u) ? 1 : -1];
typedef char lock_event_window_fits_budget[(sizeof(lock_event_window_t) <= 2688u) ? 1 : -1];

static int lock_event_method_valid(uint8_t method)
{
    /* 认证方式 0..4；告警方式 5/6（docs/04 §4.2 ALERT）。其余拒绝。 */
    if (method <= (uint8_t)LOCK_EVENT_METHOD_TEMP) { return 1; }
    if ((method == (uint8_t)LOCK_EVENT_METHOD_DOOR_LONG) ||
        (method == (uint8_t)LOCK_EVENT_METHOD_DOOR_RECOVER)) { return 1; }
    return 0;
}

static int lock_event_uid_len_valid(uint8_t len)
{
    return ((len == LOCK_EVENT_UID_LEN_4) || (len == LOCK_EVENT_UID_LEN_7) ||
            (len == LOCK_EVENT_UID_LEN_10)) ? 1 : 0;
}

static uint32_t lock_event_uid_be32(const uint8_t *uid)
{
    return ((uint32_t)uid[0] << 24) | ((uint32_t)uid[1] << 16) |
           ((uint32_t)uid[2] << 8) | (uint32_t)uid[3];
}

void lock_event_window_init(lock_event_window_t *w)
{
    if (w == NULL) { return; }
    memset(w, 0, sizeof(*w));
    w->initialized = 1u;
}

uint32_t lock_event_window_ram_bytes(void)
{
    return (uint32_t)sizeof(lock_event_window_t);
}

static uint32_t lock_event_index(const lock_event_window_t *w, uint32_t offset)
{
    uint32_t idx = w->first + offset;

    if (idx >= LOCK_EVENT_WINDOW_CAPACITY)
    {
        idx -= LOCK_EVENT_WINDOW_CAPACITY;
    }
    return idx;
}

static void lock_event_evict_oldest(lock_event_window_t *w)
{
    lock_event_t *oldest = &w->entries[w->first];

    /* 最旧条目一定是当前保留的最小事件号，淘汰水位随之推进。 */
    if (oldest->id > w->evicted_through)
    {
        w->evicted_through = oldest->id;
    }
    w->evicted_count++;
    w->first = lock_event_index(w, 1u);
    w->count--;
}

/*
 * 统一入窗校验（所有公共入口最终走此函数）：
 * 字段缺失/非法、方式/结果/时间可信度非法、凭据不合约定均拒绝，不推进事件号。
 */
static int lock_event_window_store(lock_event_window_t *w, uint64_t id,
                                   uint64_t occurred_ms, uint8_t method,
                                   uint32_t person_id, uint32_t credential_ref,
                                   const uint8_t *uid, uint8_t uid_len,
                                   uint8_t result, uint8_t time_trusted)
{
    lock_event_t *slot;

    if ((w == NULL) || (w->initialized == 0u))
    {
        return LOCK_EVENT_ERR_ARG;
    }
    if ((id < 1u) || (id > LOCK_EVENT_ID_MAX))
    {
        return LOCK_EVENT_ERR_ARG;
    }
    if (occurred_ms > LOCK_EVENT_TIME_MAX_MS)
    {
        return LOCK_EVENT_ERR_ARG;
    }
    if ((lock_event_method_valid(method) == 0) ||
        ((result != LOCK_EVENT_RESULT_OK) && (result != LOCK_EVENT_RESULT_DENY)) ||
        (time_trusted > 1u))
    {
        return LOCK_EVENT_ERR_ARG;
    }

    if ((method == LOCK_EVENT_METHOD_DOOR_LONG) || (method == LOCK_EVENT_METHOD_DOOR_RECOVER))
    {
        /* 门久开告警（docs/04 §4.2 ALERT）：result 恒 OK；不使用 UID。
         * active 不得携带 ref/凭据；recovered 用 person_id(高)/credential_ref(低) 打包 ref_id。 */
        if ((uid != NULL) || (uid_len != 0u) || (result != LOCK_EVENT_RESULT_OK))
        {
            return LOCK_EVENT_ERR_ARG;
        }
        if (method == LOCK_EVENT_METHOD_DOOR_LONG)
        {
            if ((person_id != 0u) || (credential_ref != 0u))
            {
                return LOCK_EVENT_ERR_ARG;
            }
        }
    }
    else if (method == LOCK_EVENT_METHOD_CARD)
    {
        /* 刷卡 UID 只接受 4/7/10 字节；其他长度明确拒绝，禁止截断。 */
        if (uid == NULL)
        {
            return LOCK_EVENT_ERR_ARG;
        }
        if (lock_event_uid_len_valid(uid_len) == 0)
        {
            return LOCK_EVENT_ERR_UID_LEN;
        }
        credential_ref = (uid_len == LOCK_EVENT_UID_LEN_4) ? lock_event_uid_be32(uid) : 0u;
    }
    else
    {
        if ((uid != NULL) || (uid_len != 0u))
        {
            return LOCK_EVENT_ERR_ARG; /* 仅 R 携带 UID */
        }
        if (method == LOCK_EVENT_METHOD_FP)
        {
            if (credential_ref > LOCK_EVENT_FP_PAGE_MAX)
            {
                return LOCK_EVENT_ERR_CRED;
            }
        }
        else if (credential_ref != 0u)
        {
            return LOCK_EVENT_ERR_CRED; /* P/U/T 不得携带凭据引用 */
        }
    }

    /* 严格递增（允许跳号），重复/倒退事件号不得再次入窗。 */
    if (id <= w->last_id)
    {
        return LOCK_EVENT_ERR_SEQ;
    }

    if (w->count >= LOCK_EVENT_WINDOW_CAPACITY)
    {
        lock_event_evict_oldest(w);
    }

    slot = &w->entries[lock_event_index(w, w->count)];
    memset(slot, 0, sizeof(*slot));
    slot->id = id;
    slot->occurred_ms = occurred_ms;
    slot->person_id = person_id;
    slot->credential_ref = credential_ref;
    slot->method = method;
    slot->result = result;
    slot->time_trusted = time_trusted;
    slot->uid_len = 0u;
    if (method == LOCK_EVENT_METHOD_CARD)
    {
        slot->uid_len = uid_len;
        memcpy(slot->uid, uid, (size_t)uid_len);
    }

    w->count++;
    w->last_id = id;
    return LOCK_EVENT_OK;
}

int lock_event_window_add(lock_event_window_t *w, uint64_t id, uint64_t occurred_ms,
                          uint8_t method, uint32_t person_id, uint32_t credential_ref,
                          uint8_t result, uint8_t time_trusted)
{
    if (!lock_event_method_valid(method))
    {
        return LOCK_EVENT_ERR_ARG;
    }
    if (method == LOCK_EVENT_METHOD_CARD)
    {
        uint8_t uid[LOCK_EVENT_UID_LEN_4];

        uid[0] = (uint8_t)((credential_ref >> 24) & 0xFFu);
        uid[1] = (uint8_t)((credential_ref >> 16) & 0xFFu);
        uid[2] = (uint8_t)((credential_ref >> 8) & 0xFFu);
        uid[3] = (uint8_t)(credential_ref & 0xFFu);
        return lock_event_window_store(w, id, occurred_ms, method, person_id, 0u,
                                       uid, LOCK_EVENT_UID_LEN_4, result, time_trusted);
    }
    return lock_event_window_store(w, id, occurred_ms, method, person_id, credential_ref,
                                   NULL, 0u, result, time_trusted);
}

int lock_event_window_add_uid(lock_event_window_t *w, uint64_t id, uint64_t occurred_ms,
                              uint8_t method, uint32_t person_id,
                              const uint8_t *uid, uint8_t uid_len,
                              uint8_t result, uint8_t time_trusted)
{
    if (method != LOCK_EVENT_METHOD_CARD)
    {
        return LOCK_EVENT_ERR_ARG; /* UID 入口仅用于刷卡；指纹页号走 credential_ref */
    }
    return lock_event_window_store(w, id, occurred_ms, method, person_id, 0u,
                                   uid, uid_len, result, time_trusted);
}

uint64_t lock_event_window_record(lock_event_window_t *w, uint64_t occurred_ms,
                                  uint8_t method, uint32_t person_id,
                                  uint32_t credential_ref, uint8_t result,
                                  uint8_t time_trusted)
{
    uint64_t next_id;
    int rc;

    if ((w == NULL) || (w->initialized == 0u))
    {
        return 0u;
    }
    if (w->last_id >= LOCK_EVENT_ID_MAX)
    {
        return 0u; /* 事件号耗尽，不复用旧号 */
    }
    next_id = w->last_id + 1u;
    rc = lock_event_window_add(w, next_id, occurred_ms, method, person_id,
                               credential_ref, result, time_trusted);
    return (rc == LOCK_EVENT_OK) ? next_id : 0u;
}

uint64_t lock_event_window_record_uid(lock_event_window_t *w, uint64_t occurred_ms,
                                      uint8_t method, uint32_t person_id,
                                      const uint8_t *uid, uint8_t uid_len,
                                      uint8_t result, uint8_t time_trusted)
{
    uint64_t next_id;
    int rc;

    if ((w == NULL) || (w->initialized == 0u))
    {
        return 0u;
    }
    if (w->last_id >= LOCK_EVENT_ID_MAX)
    {
        return 0u;
    }
    next_id = w->last_id + 1u;
    rc = lock_event_window_add_uid(w, next_id, occurred_ms, method, person_id,
                                   uid, uid_len, result, time_trusted);
    return (rc == LOCK_EVENT_OK) ? next_id : 0u;
}

/* 门久开告警事件：与认证事件共用事件号序列与回放通道（docs/04 §4.2 ALERT）。 */
uint64_t lock_event_window_record_alert(lock_event_window_t *w, uint64_t occurred_ms,
                                        uint8_t recovered, uint64_t ref_id,
                                        uint8_t time_trusted)
{
    uint64_t next_id;
    uint8_t method;
    uint32_t hi = 0u;
    uint32_t lo = 0u;
    int rc;

    if ((w == NULL) || (w->initialized == 0u))
    {
        return 0u;
    }
    if (w->last_id >= LOCK_EVENT_ID_MAX)
    {
        return 0u;
    }
    method = (recovered != 0u) ? (uint8_t)LOCK_EVENT_METHOD_DOOR_RECOVER
                               : (uint8_t)LOCK_EVENT_METHOD_DOOR_LONG;
    if (recovered != 0u)
    {
        hi = (uint32_t)(ref_id >> 32);
        lo = (uint32_t)(ref_id & 0xFFFFFFFFu);
    }
    next_id = w->last_id + 1u;
    rc = lock_event_window_store(w, next_id, occurred_ms, method, hi, lo,
                                 NULL, 0u, (uint8_t)LOCK_EVENT_RESULT_OK, time_trusted);
    return (rc == LOCK_EVENT_OK) ? next_id : 0u;
}

int lock_event_is_door_long(const lock_event_t *ev)
{
    if (ev == NULL) { return 0; }
    return ((ev->method == (uint8_t)LOCK_EVENT_METHOD_DOOR_LONG) ||
            (ev->method == (uint8_t)LOCK_EVENT_METHOD_DOOR_RECOVER)) ? 1 : 0;
}

int lock_event_door_long_recovered(const lock_event_t *ev)
{
    return ((ev != NULL) && (ev->method == (uint8_t)LOCK_EVENT_METHOD_DOOR_RECOVER)) ? 1 : 0;
}

uint64_t lock_event_door_long_ref(const lock_event_t *ev)
{
    if ((ev == NULL) || (ev->method != (uint8_t)LOCK_EVENT_METHOD_DOOR_RECOVER))
    {
        return 0u;
    }
    return (((uint64_t)ev->person_id) << 32) | (uint64_t)ev->credential_ref;
}

int lock_event_window_sync_plan(lock_event_window_t *w, lock_sequence_t after_id,
                                lock_event_sync_plan_t *plan)
{
    uint32_t i;
    uint32_t pending = 0u;
    uint64_t first_pending = 0u;
    int conflict = 0;
    uint64_t gap_from = 0u;
    uint64_t gap_to = 0u;

    if ((w == NULL) || (w->initialized == 0u) || (plan == NULL) ||
        (after_id > LOCK_EVENT_ID_MAX))
    {
        return LOCK_EVENT_ERR_ARG;
    }

    /*
     * 缺口判定（P1-3 整改）：不能只看淘汰水位，还要看「已分配但正文已不可回放」的事件。
     * 可回放下界 replay_min：窗口非空=最旧保留事件号（保留区间 [replay_min..last_id] 连续）；
     * 窗口为空=last_id+1（重启后 RAM 窗口已清空，无任何可回放正文）。
     * 已丢失事件号上界 lost_hi = replay_min-1（>= 已淘汰水位）。
     * afterId 落在 [0, lost_hi) 且 < last_id 时，(afterId, lost_hi] 内存在已产生但不可回放的事件
     * -> CONFLICT，缺口 [afterId+1 .. lost_hi]，禁止静默报告同步成功。
     * afterId==last_id（已同步到最新）或 afterId>=lost_hi（其后全部可回放）不报缺口。
     * afterId=0 为 docs/04 §3 重拉入口，不报缺口。
     */
    if (after_id == 0u)
    {
        pending = w->count;
        if (w->count > 0u)
        {
            first_pending = w->entries[w->first].id;
        }
    }
    else
    {
        uint64_t replay_min = (w->count > 0u) ? w->entries[w->first].id : (w->last_id + 1u);
        uint64_t lost_hi = (replay_min > 0u) ? (replay_min - 1u) : 0u;

        if ((after_id < lost_hi) && (after_id < w->last_id))
        {
            conflict = 1;
            gap_from = after_id + 1u;
            gap_to = lost_hi;
            w->conflict_count++;
            w->last_gap_after = after_id;
            w->last_gap_from = gap_from;
            w->last_gap_to = gap_to;
        }
        else
        {
            for (i = 0u; i < w->count; i++)
            {
                const lock_event_t *ev = &w->entries[lock_event_index(w, i)];
                if (ev->id > after_id)
                {
                    if (pending == 0u) { first_pending = ev->id; }
                    pending++;
                }
            }
        }
    }

    memset(plan, 0, sizeof(*plan));
    plan->conflict = (uint8_t)conflict;
    plan->count = conflict ? 0u : pending;
    plan->after_id = after_id;
    plan->first_pending_id = conflict ? 0u : first_pending;
    plan->last_retained_id = w->last_id;
    plan->gap_from = gap_from;
    plan->gap_to = gap_to;
    return conflict ? LOCK_EVENT_CONFLICT : LOCK_EVENT_OK;
}

int lock_event_window_sync_begin(lock_event_window_t *w, lock_sequence_t after_id,
                                 uint32_t *count_out)
{
    lock_event_sync_plan_t plan;
    int rc = lock_event_window_sync_plan(w, after_id, &plan);

    if (count_out != NULL)
    {
        *count_out = (rc == LOCK_EVENT_OK) ? plan.count : 0u;
    }
    return rc;
}

int lock_event_window_sync_next(const lock_event_window_t *w, lock_sequence_t after_id,
                                uint32_t *index_io, lock_event_t *out)
{
    uint32_t i;

    if ((w == NULL) || (w->initialized == 0u) || (index_io == NULL) || (out == NULL) ||
        (after_id > LOCK_EVENT_ID_MAX))
    {
        return -1;
    }
    i = *index_io;
    while (i < w->count)
    {
        const lock_event_t *ev = &w->entries[lock_event_index(w, i)];

        i++;
        if (ev->id > after_id)
        {
            *index_io = i;
            *out = *ev;
            return 1;
        }
    }
    *index_io = i;
    return 0;
}

uint32_t lock_event_window_count(const lock_event_window_t *w)
{
    if (w == NULL) { return 0u; }
    return w->count;
}

int lock_event_window_peek_at(const lock_event_window_t *w, uint32_t index,
                              lock_event_t *out)
{
    if ((w == NULL) || (out == NULL) || (index >= w->count))
    {
        return -1;
    }
    *out = w->entries[lock_event_index(w, index)];
    return 0;
}

int lock_event_window_find(const lock_event_window_t *w, uint64_t id,
                           lock_event_t *out)
{
    uint32_t i;

    if ((w == NULL) || (id == 0u))
    {
        return 0;
    }
    for (i = 0u; i < w->count; i++)
    {
        const lock_event_t *ev = &w->entries[lock_event_index(w, i)];
        if (ev->id == id)
        {
            if (out != NULL) { *out = *ev; }
            return 1;
        }
        if (ev->id > id) { break; } /* 窗口内按 id 升序 */
    }
    return 0;
}

void lock_event_window_gap_info(const lock_event_window_t *w,
                                lock_event_gap_info_t *out)
{
    if (out == NULL) { return; }
    memset(out, 0, sizeof(*out));
    if (w == NULL) { return; }
    out->conflict_count = w->conflict_count;
    out->last_after_id = w->last_gap_after;
    out->last_gap_from = w->last_gap_from;
    out->last_gap_to = w->last_gap_to;
    out->evicted_count = w->evicted_count;
    out->evicted_through = w->evicted_through;
    out->retained_count = w->count;
}

void lock_event_window_export_state(const lock_event_window_t *w,
                                    lock_event_window_state_t *out)
{
    if (out == NULL) { return; }
    memset(out, 0, sizeof(*out));
    if (w == NULL) { return; }
    out->last_id = w->last_id;
    out->evicted_through = w->evicted_through;
}

int lock_event_window_restore_state(lock_event_window_t *w,
                                    const lock_event_window_state_t *st)
{
    if ((w == NULL) || (w->initialized == 0u) || (st == NULL))
    {
        return LOCK_EVENT_ERR_ARG;
    }
    if ((st->last_id > LOCK_EVENT_ID_MAX) || (st->evicted_through > st->last_id))
    {
        return LOCK_EVENT_ERR_ARG;
    }
    /* RAM 滚动窗口不跨重启保留；清空条目但恢复高水位，旧事件号永不复用。 */
    memset(w->entries, 0, sizeof(w->entries));
    w->first = 0u;
    w->count = 0u;
    w->last_id = st->last_id;
    w->evicted_through = st->evicted_through;
    w->evicted_count = 0u;
    w->conflict_count = 0u;
    w->last_gap_after = 0u;
    w->last_gap_from = 0u;
    w->last_gap_to = 0u;
    return LOCK_EVENT_OK;
}

char lock_event_window_method_char(uint8_t method)
{
    switch (method)
    {
    case LOCK_EVENT_METHOD_PIN: return 'P';
    case LOCK_EVENT_METHOD_CARD: return 'R';
    case LOCK_EVENT_METHOD_FP: return 'F';
    case LOCK_EVENT_METHOD_REMOTE: return 'U';
    case LOCK_EVENT_METHOD_TEMP: return 'T';
    case LOCK_EVENT_METHOD_DOOR_LONG: return 'L';
    case LOCK_EVENT_METHOD_DOOR_RECOVER: return 'L';
    default: return '?';
    }
}

uint8_t lock_event_window_method_from_char(char method_char)
{
    switch (method_char)
    {
    case 'P': return LOCK_EVENT_METHOD_PIN;
    case 'R': return LOCK_EVENT_METHOD_CARD;
    case 'F': return LOCK_EVENT_METHOD_FP;
    case 'U': return LOCK_EVENT_METHOD_REMOTE;
    case 'T': return LOCK_EVENT_METHOD_TEMP;
    default: return 0xFFu;
    }
}

static int lock_event_uid_hex(const lock_event_t *ev, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    uint32_t i;

    if ((ev->uid_len != LOCK_EVENT_UID_LEN_4) && (ev->uid_len != LOCK_EVENT_UID_LEN_7) &&
        (ev->uid_len != LOCK_EVENT_UID_LEN_10))
    {
        return -1;
    }
    if (cap < ((size_t)ev->uid_len * 2u + 1u))
    {
        return -1;
    }
    for (i = 0u; i < (uint32_t)ev->uid_len; i++)
    {
        out[i * 2u] = hex[(ev->uid[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = hex[ev->uid[i] & 0x0Fu];
    }
    out[(size_t)ev->uid_len * 2u] = '\0';
    return (int)((size_t)ev->uid_len * 2u);
}

int lock_event_window_format_event(const lock_event_t *ev, char *out, size_t cap)
{
    char uid_hex[LOCK_UID_MAX_BYTES * 2u + 1u];
    const char *kind;
    const char *result_txt;
    int n;

    if ((ev == NULL) || (out == NULL) || (cap == 0u))
    {
        return -1;
    }
    if ((ev->person_id > 0xFFFFFFFFu) ||
        ((ev->result != LOCK_EVENT_RESULT_OK) && (ev->result != LOCK_EVENT_RESULT_DENY)) ||
        (ev->time_trusted > 1u) || (lock_event_method_valid(ev->method) == 0))
    {
        return -1;
    }
    if ((ev->method == LOCK_EVENT_METHOD_DOOR_LONG) || (ev->method == LOCK_EVENT_METHOD_DOOR_RECOVER))
    {
        /* 门久开告警内部传输 JSON（docs/04 §4.2 ALERT）：不复用 UNLOCK/DENY 语义。 */
        if (ev->result != LOCK_EVENT_RESULT_OK) { return -1; }
        if (ev->method == LOCK_EVENT_METHOD_DOOR_LONG)
        {
            if ((ev->person_id != 0u) || (ev->credential_ref != 0u)) { return -1; }
            n = snprintf(out, cap,
                         "{\"id\":%" PRIu64 ",\"occurredMs\":%" PRIu64
                         ",\"alert\":\"door_long\",\"status\":\"active\",\"timeTrusted\":%u}",
                         ev->id, ev->occurred_ms, (unsigned)ev->time_trusted);
        }
        else
        {
            uint64_t ref = lock_event_door_long_ref(ev);
            n = snprintf(out, cap,
                         "{\"id\":%" PRIu64 ",\"occurredMs\":%" PRIu64
                         ",\"alert\":\"door_long\",\"status\":\"recovered\",\"refId\":%" PRIu64
                         ",\"timeTrusted\":%u}",
                         ev->id, ev->occurred_ms, ref, (unsigned)ev->time_trusted);
        }
        if ((n < 0) || ((size_t)n >= cap)) { return -1; }
        return n;
    }

    kind = (ev->result == LOCK_EVENT_RESULT_OK) ? "UNLOCK" : "DENY";
    result_txt = (ev->result == LOCK_EVENT_RESULT_OK) ? "ok" : "deny";

    if (ev->method == LOCK_EVENT_METHOD_CARD)
    {
        if (lock_event_uid_hex(ev, uid_hex, sizeof(uid_hex)) < 0)
        {
            return -1;
        }
        n = snprintf(out, cap,
                     "{\"id\":%" PRIu64 ",\"occurredMs\":%" PRIu64
                     ",\"kind\":\"%s\",\"method\":\"R\",\"result\":\"%s\","
                     "\"personId\":%" PRIu32 ",\"timeTrusted\":%u,\"uid\":\"%s\"}",
                     ev->id, ev->occurred_ms, kind, result_txt,
                     ev->person_id, (unsigned)ev->time_trusted, uid_hex);
    }
    else if (ev->method == LOCK_EVENT_METHOD_FP)
    {
        if (ev->credential_ref > LOCK_EVENT_FP_PAGE_MAX)
        {
            return -1;
        }
        n = snprintf(out, cap,
                     "{\"id\":%" PRIu64 ",\"occurredMs\":%" PRIu64
                     ",\"kind\":\"%s\",\"method\":\"F\",\"result\":\"%s\","
                     "\"personId\":%" PRIu32 ",\"timeTrusted\":%u,"
                     "\"credentialRef\":%" PRIu32 "}",
                     ev->id, ev->occurred_ms, kind, result_txt,
                     ev->person_id, (unsigned)ev->time_trusted, ev->credential_ref);
    }
    else
    {
        if (ev->credential_ref != 0u)
        {
            return -1;
        }
        n = snprintf(out, cap,
                     "{\"id\":%" PRIu64 ",\"occurredMs\":%" PRIu64
                     ",\"kind\":\"%s\",\"method\":\"%c\",\"result\":\"%s\","
                     "\"personId\":%" PRIu32 ",\"timeTrusted\":%u}",
                     ev->id, ev->occurred_ms, kind,
                     lock_event_window_method_char(ev->method), result_txt,
                     ev->person_id, (unsigned)ev->time_trusted);
    }
    if ((n < 0) || ((size_t)n >= cap))
    {
        return -1;
    }
    return n;
}

int lock_event_window_format_display(const lock_event_t *ev, char *out, size_t cap)
{
    char person[24];
    int n;

    if ((ev == NULL) || (out == NULL) || (cap == 0u))
    {
        return -1;
    }
    if (lock_event_is_door_long(ev) != 0)
    {
        n = snprintf(out, cap,
                     "{\"id\":%" PRIu64 ",\"occurredMs\":%" PRIu64
                     ",\"alert\":\"door_long\",\"status\":\"%s\",\"timeTrusted\":%u}",
                     ev->id, ev->occurred_ms,
                     (lock_event_door_long_recovered(ev) != 0) ? "recovered" : "active",
                     (unsigned)ev->time_trusted);
        if ((n < 0) || ((size_t)n >= cap)) { return -1; }
        return n;
    }
    if (ev->person_id == 0u)
    {
        (void)snprintf(person, sizeof(person), "--");
    }
    else
    {
        (void)snprintf(person, sizeof(person), "u#%lu", (unsigned long)ev->person_id);
    }
    n = snprintf(out, cap,
                 "{\"id\":%" PRIu64 ",\"occurredMs\":%" PRIu64
                 ",\"method\":\"%c\",\"person\":\"%s\",\"result\":\"%s\","
                 "\"timeTrusted\":%u}",
                 ev->id, ev->occurred_ms, lock_event_window_method_char(ev->method),
                 person, (ev->result == LOCK_EVENT_RESULT_OK) ? "ok" : "deny",
                 (unsigned)ev->time_trusted);
    if ((n < 0) || ((size_t)n >= cap))
    {
        return -1;
    }
    return n;
}
#endif /* LOCK_INTEG || LOCK_EVENT_WINDOW_HOST_TEST */
