/*
 * net_board —— 板端 v6 协议会话引擎（HELLO/SYNC/STAT/AUTH/SETPW 及管理指令）。
 *
 * 依据：docs/04-通信协议.md（RFC 7464 记录、紧凑 JSON 子集、v6 字段顺序/错误码/WAIT 与终态）、
 *       docs/archive/38-v0.4.0网络接入与TLS实施汇总.md（连接状态/会话/投递/回包）、
 *       docs/07（管理口令加盐验证、失败锁定跨重连保留、断线清授权）。
 *
 * 边界：
 *   - 纯 C、无 HAL/RTOS/mbedtls 依赖；不直接触碰锁控逻辑；
 *   - 传输明文由上层（net_tls 解密后）喂入 net_board_feed()，输出经 ops.write()
 *     （板端绑定 net_tls_write）发送；TLS 未建立前不得调用 net_board_connection_up()；
 *   - 所有管理动作经 ops 回调投递（板端绑定 01 的 rtos_admin_submit / 会话守卫 /
 *     lock_integ 管理 API），本模块不直接修改权限或凭据；
 *   - AUTH 仅通过 ops.password_verify()（加盐哈希）校验，不保存口令明文；
 *     连续失败 5 次锁定 300 秒（通过 ops.lockout_load/save 跨重连/重启保留）；
 *   - 断线（net_board_connection_down）立即清空管理会话、取消异步操作、清空待决
 *     请求与回放状态；重连必须重新 HELLO → SYNC → STAT，不重放任何写指令。
 */
#ifndef NET_BOARD_H
#define NET_BOARD_H

#include <stdint.h>
#include "lock_credential_page.h"
#include <stddef.h>
#include "lock_pin_limits.h"

#define NET_BOARD_MAX_RECORD      2048u /* 单条 v6 记录上限（含 0x1E 与 0x0A） */
#define NET_BOARD_ARGS_MAX        288u  /* 入站 payload 原文/字符串缓冲上限 */
#define NET_BOARD_WIRE_MAX        1856u /* 单条出站记录缓冲上限 */
#define NET_BOARD_OUT_BUF_SIZE    4064u /* 出站环形缓冲（原 4096 压 32B 纳入 LOCK_INTEG 实网 RAM 预算；仍 ≥2×单帧 1856） */
#define NET_BOARD_CACHE_DEPTH     4u    /* 重复请求应答缓存深度 */
#define NET_BOARD_REPLY_MAX       384u /* 缓存单条应答 wire 上限 */

#define NET_BOARD_SESSION_MS      300000u /* 管理会话空闲 300 s */
#define NET_BOARD_LOCKOUT_MS      300000u /* AUTH 连续失败 5 次锁定 300 s */
#define NET_BOARD_HELLO_TIMEOUT_MS 8000u  /* 首帧（HELLO 应答）8 s */
#define NET_BOARD_ADMIN_TIMEOUT_MS 30000u /* 异步录卡/录指纹/删指纹 30 s */
#define NET_BOARD_ADMIN_OP_MASK   0x03FFFFFEu  /* bit n = 允许操作号 n；bit1..bit25 覆盖 1..7、8..14、15 与 16..25 人员管理 */

/* HELLO firmware 值末尾附加该能力后缀，声明本固件支持 6～12 位 PIN（docs/04 §2）。
 * 网关仅对带该后缀的已认证固件放开长码；旧固件不带后缀仍只允许六位。 */
#define NET_BOARD_FW_PIN_SUFFIX "-p12"

/* 管理操作号（与 lock_integ_admin_op_t 一致；本头不引入 lock_integ.h）。 */
#define NET_BOARD_OP_PIN_SET      1u
#define NET_BOARD_OP_CARD_ENROLL  3u
#define NET_BOARD_OP_CARD_REVOKE  4u
#define NET_BOARD_OP_FP_ENROLL    5u
#define NET_BOARD_OP_FP_DELETE    6u
#define NET_BOARD_OP_REMOTE_UNLOCK 7u
/* TEMPPW / MODE 板端管理操作号（docs/43 §3，2026-12-27 新增）。 */
#define NET_BOARD_OP_MODE_PEEK_GET 8u
#define NET_BOARD_OP_MODE_PEEK_SET 9u
#define NET_BOARD_OP_TEMP_ADD      10u
#define NET_BOARD_OP_TEMP_LIST     11u
#define NET_BOARD_OP_TEMP_GET      12u
#define NET_BOARD_OP_TEMP_DEL      13u
#define NET_BOARD_OP_TEMP_CLR      14u
/* 管理员改密：携带新摘要（salt/hash/iter），由 rtos_admin 串行落盘；不改变单参数帧。 */
#define NET_BOARD_OP_PASSWORD_SET  15u
/* v0.6.0 人员管理与凭据绑定（docs/04 §3.1；op16..25 与 lock_integ/rtos_admin 一致）。 */
#define NET_BOARD_OP_USER_ADD        16u
#define NET_BOARD_OP_USER_LIST       17u
#define NET_BOARD_OP_USER_GET        18u
#define NET_BOARD_OP_USER_NEXT       19u
#define NET_BOARD_OP_USER_RENAME     20u
#define NET_BOARD_OP_USER_SET_ENABLED 21u
#define NET_BOARD_OP_USER_DEL        22u
#define NET_BOARD_OP_CARDBIND        23u
#define NET_BOARD_OP_FPBIND          24u
#define NET_BOARD_OP_PINBIND         25u
/* docs/04 §3.1 姓名 UTF-8 字节上限（24 码点最宽 96 B）+ NUL。 */
#define NET_BOARD_NAME_MAX           96u
#define NET_BOARD_NAME_CAP           (NET_BOARD_NAME_MAX + 1u)
/* 临时码 ref 文本缓冲（'t' + 16 位小写十六进制 + NUL），与 lock_pin_policy 一致。 */
#define NET_BOARD_TEMP_REF_CAP     18u

/* 01 rtos_admin 结果类别（与 rtos_admin.h 数值一致）。 */
#define NET_BOARD_RES_FINAL       0u
#define NET_BOARD_RES_ACCEPTED    1u

/* 事件窗口事件（由 ops.sync_next/live_poll 提供，与 lock_event_t 字段对应）。 */
#define NET_BOARD_EV_UNLOCK       0u
#define NET_BOARD_EV_DENY         1u
#define NET_BOARD_EV_ALERT        2u /* 门久开告警 ALERT（docs/04 §4.2，复用事件号与 SYNC 回放） */

typedef struct
{
    uint64_t id;           /* 事件号（1..2^53-1） */
    uint64_t occurred_ms;  /* 发生时间 UTC 毫秒，0=未知 */
    uint8_t  time_trusted; /* 1=时间可信 */
    uint8_t  kind;         /* NET_BOARD_EV_UNLOCK / DENY */
    char     method;       /* 'P','R','F','U','T' */
    uint32_t person_id;    /* 网关 userId，0=未绑定 */
    uint16_t page;         /* F: 指纹页号 0..999 */
    uint8_t  uid[10];      /* R: 原始 UID 字节 */
    uint8_t  uid_len;      /* R: 4/7/10，其他 0 */
    /* NET_BOARD_EV_ALERT：门久开告警（docs/04 §4.2），复用事件号与 SYNC 回放。 */
    uint8_t  alert_status; /* 0=active，1=recovered */
    uint64_t ref_id;       /* recovered：对应 active 事件号；active=0 */
} net_board_event_t;

typedef struct
{
    uint32_t req_id;     /* 本模块分配的操作号（结果原样回填） */
    uint8_t  op;         /* NET_BOARD_OP_* / lock_integ_admin_op_t */
    uint32_t user_id;
    uint32_t timeout_ms;
    uint16_t page;
    uint8_t  uid[10];
    uint8_t  uid_len;
    char     pin[LOCK_PIN_TEXT_CAP]; /* PIN_SET / TEMP_ADD：6～12 位数字 + NUL */
    /* TEMPPW / MODE 管理补充字段（未用字段保持 0，处理方按 op 忽略）。 */
    uint32_t expire_sec; /* TEMP_ADD：过期 Unix 秒 */
    uint16_t max_uses;   /* TEMP_ADD：0=不限，1..255 */
    uint8_t  index;      /* TEMP_GET：0..31 */
    uint8_t  flag;       /* MODE_PEEK_SET：0=关闭，1=开启 */
    char     ref[NET_BOARD_TEMP_REF_CAP]; /* TEMP_DEL：'t' + 16 位十六进制 */
    /* PASSWORD_SET（改密）：由 ops.password_prepare 生成的新摘要（非明文），交 Input 串行落盘。 */
    uint8_t  salt[16];    /* 管理员盐（固定 16B） */
    uint8_t  salt_len;    /* 必须 16 */
    uint8_t  hash[32];    /* PBKDF2-HMAC-SHA256 摘要（固定 32B） */
    uint8_t  hash_len;    /* 必须 32 */
    uint32_t iterations;  /* PBKDF2 迭代次数 */
    /* v0.6.0 人员管理补充字段（未用字段保持 0/空）。 */
    uint32_t after_user_id; /* USER NEXT 游标（0=从头） */
    char     name[NET_BOARD_NAME_CAP]; /* USER ADD/RENAME 姓名（UTF-8，≤96 B + NUL） */
} net_board_admin_req_t;

typedef struct
{
    uint32_t req_id;
    uint8_t  op;
    int32_t  rc;         /* 0=成功；负值同 lock_integ 错误码 */
    uint16_t page;
    uint8_t  kind;       /* NET_BOARD_RES_FINAL / NET_BOARD_RES_ACCEPTED */
    uint8_t  uid[10];    /* CARDADD 成功终态真实 UID（无则 uid_len=0） */
    uint8_t  uid_len;
    /* TEMPPW / MODE 查询类结果字段（写操作或无数据时保持 0，处理方按 op 忽略）。 */
    uint16_t count;      /* TEMP_LIST：有效项数量 */
    uint8_t  flag;       /* MODE_PEEK_GET：0=关闭，1=开启 */
    uint32_t expire_sec; /* TEMP_GET：过期 Unix 秒 */
    uint16_t max_uses;   /* TEMP_GET：0=不限 */
    uint8_t  left;       /* TEMP_GET：剩余次数（0=不限或已耗尽） */
    char     ref[NET_BOARD_TEMP_REF_CAP]; /* TEMP_GET：ref（脱敏，仅引用） */
    /* v0.6.0 人员管理查询结果（写操作或无数据时保持 0/空）。 */
    uint32_t user_id;    /* USER NEXT：找到的编号（0=末尾） */
    uint8_t  found;      /* USER NEXT：1=找到 */
    uint8_t  enabled;    /* USER NEXT：0=停用，1=启用 */
    char     name[NET_BOARD_NAME_CAP]; /* USER GET / NEXT：姓名 */
} net_board_admin_result_t;

typedef struct
{
    void *user;

    /* 设备快照（STAT）：0=成功，写入 state(0..8)/cards(0..256)/fps(0..1000)。 */
    int (*stat)(void *user, uint8_t *state, uint16_t *cards, uint16_t *fps);

    /* 管理口令加盐哈希校验：1=匹配，0=不匹配，<0=错误。password 为 UTF-8 字节（NUL 结尾）。 */
    int (*password_verify)(void *user, const char *password, size_t len);

    /* 改密：校验新口令策略并派生新摘要（在 Net 任务调用，不落盘；明文不外传）。
     * 返回 1=成功并写 salt/hash/iterations；0=策略不合法；<0=内部错误。可为 NULL（则 SETAPW 回 UNSUPPORTED）。 */
    int (*password_prepare)(void *user, const char *password, size_t len,
                            uint8_t *salt, uint8_t *salt_len,
                            uint8_t *hash, uint8_t *hash_len, uint32_t *iterations);

    /* AUTH 失败计数/锁定截止（Unix 秒）持久化（可为 NULL）。 */
    int (*lockout_load)(void *user, uint8_t *fails, uint32_t *until_unix);
    int (*lockout_save)(void *user, uint8_t fails, uint32_t until_unix);

    /* 管理会话守卫（01 rtos_admin_session_open/close）；返回 0 成功。 */
    int (*session_open)(void *user, uint32_t session_id, uint32_t op_mask);
    void (*session_close)(void *user, uint32_t session_id);

    /* 管理请求投递（01 rtos_admin_submit）：0=已入队，-2=忙，-1=参数错。 */
    int (*admin_submit)(void *user, const net_board_admin_req_t *req);
    /* 结果轮询（01 rtos_admin_take_result）：1=取到，0=无。 */
    int (*admin_poll)(void *user, net_board_admin_result_t *res);
    /* 断线取消进行中的异步管理操作（01 接线：rtos_admin_session_close 后由 Input 取消）。 */
    void (*admin_cancel)(void *user);

    /* 可选只读查询（NULL → 返回 BUSY 1）。 */
    int (*pw_info)(void *user, uint32_t *user_id); /* 0=成功，*user_id=0 表示未绑定 */
    int (*cards_count)(void *user, uint16_t *count);
    int (*list)(void *user, int fp, int cursor, lock_credential_page_t *out);
    int (*fpcnt)(void *user, uint16_t *count);

    /* 事件窗口（01/05 接线）：sync_plan 返回 0 或 10(CONFLICT)；sync_next 返回 1=取到。 */
    int (*sync_plan)(void *user, uint64_t after_id, uint32_t *count, int *conflict);
    int (*sync_next)(void *user, uint64_t after_id, uint32_t *index_io, net_board_event_t *ev);
    int (*live_poll)(void *user, uint64_t after_cursor, net_board_event_t *ev);
    int (*event_reserve)(void *user, uint64_t *id);

    /* 可信时间：HELLO/TIME 校时（0=成功）；UTC 毫秒（*trusted=1 可信，否则 0）。 */
    int (*time_set)(void *user, uint32_t unix_sec);
    uint64_t (*utc_ms)(void *user, uint8_t *trusted);

    /* 输出：把已编码记录交给 TLS 发送；>0 已消耗字节数，0=忙（稍后重试），<0=失败。 */
    int (*write)(void *user, const uint8_t *data, size_t len);

    /* 可选诊断（不含口令/PIN/UID/密钥）。 */
    void (*on_log)(void *user, const char *msg);
} net_board_ops_t;

typedef struct
{
    uint64_t seq;
    char     op[12];
    uint16_t payload_len;
    char     payload[NET_BOARD_ARGS_MAX];
    uint16_t wire_len;
    /* Large lists retain immutable rows instead of four full JSON buffers. */
    union
    {
        char wire[NET_BOARD_REPLY_MAX];
        lock_credential_page_t rows;
    } reply;
} net_board_cache_entry_t;

typedef struct
{
    char     device_id[49];
    char     firmware[49];
    net_board_ops_t ops;

    /* 连接/握手状态 */
    uint8_t  hello_sent;
    uint8_t  hello_done;
    uint8_t  synced;
    uint8_t  stat_sent;
    uint8_t  fatal;
    uint32_t hello_started_ms;
    uint64_t hello_seq;

    /* 请求去重 */
    uint64_t max_req_seq;
    net_board_cache_entry_t cache[NET_BOARD_CACHE_DEPTH];
    uint8_t  cache_next;

    /* 管理会话与锁定 */
    uint32_t admin_session;
    uint32_t admin_at_ms;
    uint32_t session_counter;
    uint8_t  auth_fails;
    uint32_t lock_until_ms;
    uint32_t lock_until_unix;

    /* 异步管理操作 */
    uint8_t  pending_valid;
    uint8_t  pending_reply_sent; /* 1=CARDADD/FPADD 已回 WAIT，仅等终态事件 */
    uint8_t  pending_op;
    uint32_t pending_seq;
    uint32_t pending_req_id;
    uint16_t pending_payload_len;
    char     pending_payload[NET_BOARD_ARGS_MAX];
    uint32_t pending_started_ms;
    uint32_t next_req_id;

    /* SYNC 回放与实时事件 */
    uint8_t  replay_active;
    uint64_t replay_after_id;
    uint32_t replay_index;
    uint32_t replay_remaining;
    uint64_t event_cursor;

    /* 入站记录拆分（0x1E ... 0x0A） */
    char     line_buf[NET_BOARD_MAX_RECORD];
    uint16_t line_len;
    uint8_t  line_active;
    uint8_t  line_discard;

    /* 出站环形缓冲 */
    uint8_t  out_buf[NET_BOARD_OUT_BUF_SIZE];
    uint16_t out_head;
    uint16_t out_tail;
    uint16_t out_count;

    /* 组帧临时缓冲（单实例，避免占用任务栈） */
    char     tx_scratch[NET_BOARD_WIRE_MAX];

    /* 统计（诊断/测试） */
    uint32_t stat_frames_in;
    uint32_t stat_frames_out;
    uint32_t stat_invalid;
    uint32_t stat_auth_ok;
    uint32_t stat_auth_fail;
    uint32_t stat_events_sent;
    uint32_t stat_admin_ok;
    uint32_t stat_admin_fail;
    uint32_t stat_dropped;
} net_board_t;

/* 初始化（清空状态并保存 device_id/firmware 与 ops 副本）；0=成功。 */
int net_board_init(net_board_t *nb, const char *device_id, const char *firmware,
                   const net_board_ops_t *ops);

/* TLS 已建立：清连接态、发送 HELLO 首帧并启动 8 s 首帧计时。0=成功。 */
int net_board_connection_up(net_board_t *nb, uint32_t now_ms);

/* 链路断开/重建前：清会话/待决/回放/缓存/出站缓冲，保留 AUTH 失败计数与锁定。 */
void net_board_connection_down(net_board_t *nb);

/* 喂入 TLS 解密后的明文字节（可含多条/半条记录）。 */
void net_board_feed(net_board_t *nb, const uint8_t *data, size_t len, uint32_t now_ms);

/* 周期推进：刷新出站、推进 SYNC 回放/实时事件、轮询管理结果、检查超时与会话。 */
void net_board_loop(net_board_t *nb, uint32_t now_ms);

/* 当前状态查询。 */
int net_board_hello_done(const net_board_t *nb);
int net_board_synced(const net_board_t *nb);
int net_board_fatal(const net_board_t *nb);
uint32_t net_board_admin_session(const net_board_t *nb);

/* 本地维护：设置可信时间后同步清理锁定（可选；板端校时后调用）。 */
void net_board_note_time(const net_board_t *nb);

#endif /* NET_BOARD_H */
