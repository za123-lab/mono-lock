#ifndef LOCK_INTEG_H
#define LOCK_INTEG_H

#include <stdint.h>
#include "lock_credential_page.h"
#include "lock_auth.h"
#include "hall_sensor.h"
#include "lock_pin_policy.h"

/*
 * P0 离线电子锁整机集成编排（仅 -ExtraDefines LOCK_INTEG 构建；默认构建不引用、不配置外接引脚）。
 *
 * 作用：在 Input 任务每 10 ms 周期里，把三种认证方式接到同一个统一认证/开锁状态机上：
 *   - 矩阵键盘 PIN：bsp_keypad_scan → keypad_matrix → key_input → lock_cred_pin_match；
 *   - 指纹：fp_auth_poll（FPM10A 采集+搜索）→ 命中即合法；
 *   - RFID：Bus 任务读卡（rc522）→ rfid_card 去抖 → lock_cred_card_match。
 * 认证成功经 lock_auth 触发一次开锁：调用 rtos_app_notify_unlock() 让 Lock 任务点亮 LED1，
 * 5 s 后由 Lock 任务自动回锁（docs/04 §4.1、docs/01 F4）。失败/锁定由本层驱动 RGB/蜂鸣/语音。
 * 霍尔门态（hall_sensor）仅提示，不参与授权。所有串口报告行不含 PIN/完整卡号。
 *
 * 边界：外接引脚（键盘/指纹/RC522）在 docs/03 仍为草案，本镜像仅用于课程整机演示，默认构建不启用。
 */
void lock_integ_loop(uint32_t loopn, uint32_t now_ms);

/* J-Link / 串口诊断可观测计数。 */
extern volatile uint32_t g_integ_inited;   /* 1=外设已初始化 */
extern volatile uint32_t g_integ_attempts; /* 认证尝试次数 */
extern volatile uint32_t g_integ_ok;       /* 成功开锁次数 */
extern volatile uint32_t g_integ_deny;     /* 拒绝次数（含锁定期） */
extern volatile uint32_t g_integ_ev_err;   /* 05 事件窗口写入失败累计次数（每次写失败另出 EVW 串口行） */
extern volatile uint32_t g_integ_ev_persist_err; /* 事件号高水位落盘失败累计次数（分区未确认时不落盘、不计） */

/*
 * 主机模拟器只读快照（仅 LOCK_INTEG 构建链接；板端不使用）。
 * 把内部静态 s_auth / s_hall 拷出，供 SIM-1 输出 authState/failCount/door，
 * 不改变任何裁决逻辑与状态。auth_out/hall_out 允许为 NULL。
 */
void lock_integ_debug_snapshot(lock_auth_t *auth_out, hall_sensor_t *hall_out);

/*
 * 最近一次指纹命中的库内页号（0..999）；无命中或未初始化时为 FP_AUTH_PAGE_NONE。
 * 供上层按指纹页号查询人员权限，或供主机模拟器只读观测（不改变任何裁决逻辑）。
 */
uint16_t lock_integ_last_finger_page(void);

/* 最近一次认证归属人员（02 lock_access 按卡/指纹页查询；0=未绑定）。只读观测。 */
uint32_t lock_integ_last_person(void);
#include "lock_event_window.h"
void lock_integ_set_event_log(int (*load)(lock_event_window_t *),
                              int (*append)(const lock_event_t *));

/* 05 事件窗口当前保留条数（观测用，验证认证事件已记录）。 */
uint32_t lock_integ_event_count(void);
/* 05 事件窗口中指定结果（LOCK_EVENT_RESULT_OK / DENY）的条数，只读。 */
uint32_t lock_integ_event_result_count(uint8_t result);
/* 05 事件窗口只读按索引读取（0..event_count-1），返回 0 成功；供 05 回放/对账。 */
int lock_integ_event_peek_at(uint32_t index, lock_event_t *out);
/* 注入 02 lock_access 存储后端（SIM/未来板端持久化）；须在 lock_integ_loop 初始化前调用。 */
struct lock_access_store;
void lock_integ_set_access_store(const struct lock_access_store *store);

/*
 * ---- 01 业务接入整改（2026-12-26，R2 契约）----
 *
 * 权限单一事实来源：卡=lock_access_card_authorize；指纹=lock_access_fp_lookup 存在性；
 * 普通 PIN=02 verifier + 03 策略；PIN SUBMIT 在持久化就绪时经 lock_pin_bridge_authenticate
 * （只认 granted，store_error 拒绝且不计密码失败），否则按演示路径直接裁决普通 PIN、
 * 临时码一律失败关闭。存储/策略失败输出脱敏行 `SE m=<P|T> store=1`；告警事件只经
 * `AL ev=<标签>` 输出（不写入 05 认证事件窗口）。
 */

/* 绑定临时码签发所需随机源（NULL 或 fill==NULL 清除绑定→ temp_add 拒绝）。
 * 初始化前后调用均可；初始化时自动重新应用已绑定项。板端硬件 RNG 未核前保持未绑定。 */
void lock_integ_bind_random(const lock_pin_random_if_t *random);
/* 注入可信时间（Unix 秒 + trusted；unix_sec=0 或 trusted=0 时拒绝临时码，普通码不受影响）。 */
void lock_integ_set_clock(uint32_t unix_sec, uint8_t trusted);
/* 注入可信本地时分（供 04 勿扰判定；time_known=0 按日间；不改变认证时间契约）。 */
void lock_integ_set_local_time(uint8_t time_known, uint8_t hour, uint8_t minute);
/* 勿扰模式：0=OFF/1=ON/2=AUTO（默认 AUTO，[22:00,07:00) 静音普通声音）。 */
void lock_integ_set_dnd(uint8_t mode);

/*
 * 临时码管理（仅本机维护/主机测试，不进按键轮询路径；需持久化就绪）：
 * 返回 0=成功；>0=03 lock_pin_temp_status_t 业务错误；<0=lock_access_rc_t 存储/状态错误。
 * 默认 NULL store 演示路径禁止签发（返回 -5 LOCK_ACCESS_ERR_STORE）。
 */
int lock_integ_temp_add(const char *pin_text, uint32_t expire_sec, uint16_t max_uses,
                        char *ref_out, uint32_t ref_cap);
int lock_integ_temp_del(const char *ref);
int lock_integ_set_peek(int enabled);
int lock_integ_get_peek(void);
uint32_t lock_integ_temp_count(void);

/* 撤销卡/指纹页凭据（管理员在线由入口临时置位，成功后落盘；落盘失败回滚并返回错误）。 */
int lock_integ_card_remove_uid(const uint8_t *uid, uint8_t uid_len);
/* 维护/测试登记：指定 userId 建人员与按 UID（4/7/10 字节）绑卡，落盘失败回滚内存新增。 */
int lock_integ_user_add_with_id(uint32_t user_id, const char *name);
int lock_integ_card_add_uid(const uint8_t *uid, uint8_t uid_len, uint32_t user_id);
int lock_integ_fp_remove_page(uint16_t page);

/* 只读观测。 */
int lock_integ_store_ready(void);    /* 1=02 初始化成功且读写回调齐全 */
int lock_integ_pin_load_failed(void);/* 1=02/03 策略装载失败（PIN 失败关闭） */
int lock_integ_random_bound(void);   /* 1=已显式绑定随机源 */

/*
 * ---- v0.3.x/L2 管理入口（改密 / 登记卡 / 双采录指纹 / 指定删除 / 用户解绑）----
 *
 * 授权约定：所有管理操作必须携带「已认证管理会话」的 session_id，并经调用方注入的守卫
 * 回调校验会话与操作权限。整机默认未绑定守卫 → 全部管理操作返回 LOCK_ACCESS_ERR_AUTH(-8)，
 * 不提供按键/串口后门，也不写死管理口令。网络会话接入后由会话层在鉴权成功时绑定守卫；
 * 主机联调用替身守卫（仅测试代码绑定）。
 *
 * 保存时机与返回约定：每次内存变更后立即调用 02 lock_access_flush 原子落盘；仅当落盘成功
 * 才返回 0。落盘失败时从旧快照重新装载（02 lock_access_load + 03 lock_pin_bridge_load）
 * 回滚内存，返回负值（LOCK_ACCESS_ERR_STORE=-5 等）。未接持久化（store_ready==0）一律
 * 返回 -5，不把内存演示当持久成功。同步接口直接返回最终 rc；异步接口返回 0=已受理，
 * 终态通过 lock_integ_admin_status() 的 last_rc 读取（0=成功，负值=失败/取消/超时）。
 * 取消、超时、模块失败、写盘失败均不报成功。日志只输出脱敏 `MG op=<op> rc=<rc>`，不含
 * PIN/卡号/指纹页明文。
 */
typedef enum
{
    LOCK_INTEG_ADMIN_OP_PIN_SET = 1,      /* 改普通密码（6～12 位数字，保留前导零） */
    LOCK_INTEG_ADMIN_OP_USER_UNBIND = 2,  /* 用户解绑：仅清归属，卡/指纹/PIN 本体保留 */
    LOCK_INTEG_ADMIN_OP_CARD_ENROLL = 3,  /* 从读卡器登记一张卡 */
    LOCK_INTEG_ADMIN_OP_CARD_REVOKE = 4,  /* 撤销一张卡的权限（删除卡本体） */
    LOCK_INTEG_ADMIN_OP_FP_ENROLL = 5,    /* 双采录入一枚指纹模板并登记权限 */
    LOCK_INTEG_ADMIN_OP_FP_DELETE = 6,    /* 删除指定页指纹模板并撤销权限 */
    LOCK_INTEG_ADMIN_OP_REMOTE_UNLOCK = 7, /* 管理员授权远程开锁（仅待机且无异步操作；事件 U） */
    /* ---- TEMPPW / MODE 板端管理（docs/43 §3，2026-12-27 新增）----
     * 8..14 与 net_board.h 的 NET_BOARD_OP_* 及 rtos_admin 掩码位一一对应。 */
    LOCK_INTEG_ADMIN_OP_MODE_PEEK_GET = 8, /* MODE PEEK 查询：结果 enabled（0/1） */
    LOCK_INTEG_ADMIN_OP_MODE_PEEK_SET = 9, /* MODE PEEK 设置：req.flag=0/1，成功空结果 */
    LOCK_INTEG_ADMIN_OP_TEMP_ADD = 10,     /* TEMPPW ADD：pin/expireSec/maxUses */
    LOCK_INTEG_ADMIN_OP_TEMP_LIST = 11,    /* TEMPPW LIST：结果 count（有效项数量） */
    LOCK_INTEG_ADMIN_OP_TEMP_GET = 12,     /* TEMPPW 按索引详情：ref/expireSec/maxUses/left */
    LOCK_INTEG_ADMIN_OP_TEMP_DEL = 13,     /* TEMPPW DEL：按 ref 删除 */
    LOCK_INTEG_ADMIN_OP_TEMP_CLR = 14,     /* TEMPPW CLR：清空全部临时码 */
    LOCK_INTEG_ADMIN_OP_PASSWORD_SET = 15, /* 管理员改密：落盘新 PBKDF2 摘要（salt/hash/iter） */
    /* ---- v0.6.0 人员管理（docs/04 §3.1；op16..25，与 rtos_admin.h/net_board.h 一一对应）---- */
    LOCK_INTEG_ADMIN_OP_USER_ADD = 16,        /* USER ADD：userId 由网关分配，name */
    LOCK_INTEG_ADMIN_OP_USER_LIST = 17,       /* USER LIST：结果 count（含停用） */
    LOCK_INTEG_ADMIN_OP_USER_GET = 18,        /* USER {userId}：结果 name */
    LOCK_INTEG_ADMIN_OP_USER_NEXT = 19,       /* USER NEXT [afterUserId]：最小后继 */
    LOCK_INTEG_ADMIN_OP_USER_RENAME = 20,     /* USER RENAME：改名 */
    LOCK_INTEG_ADMIN_OP_USER_SET_ENABLED = 21,/* USER SET_ENABLED：flag=0/1 */
    LOCK_INTEG_ADMIN_OP_USER_DEL = 22,        /* USER DEL：停用人员拒绝 */
    LOCK_INTEG_ADMIN_OP_CARDBIND = 23,        /* CARDBIND：userId=0 表示 null 解绑 */
    LOCK_INTEG_ADMIN_OP_FPBIND = 24,          /* FPBIND：userId=0 表示 null 解绑 */
    LOCK_INTEG_ADMIN_OP_PINBIND = 25          /* PINBIND：userId=0 表示 null 解绑 */
} lock_integ_admin_op_t;

/* 授权守卫：返回 1=该会话已认证且允许执行 op；0=拒绝。ctx 由绑定方提供。 */
typedef int (*lock_integ_admin_guard_fn)(void *ctx, uint32_t session_id, uint8_t op);
/* 绑定/解绑管理会话守卫（fn=NULL 解绑；解绑后所有管理操作拒绝）。 */
void lock_integ_bind_admin_guard(lock_integ_admin_guard_fn fn, void *ctx);

/* 管理操作扩展错误码（负值；-1..-9 仍沿用 lock_access_rc_t）。 */
#define LOCK_INTEG_ADMIN_ERR_CANCELLED (-20) /* 操作被取消，不报成功 */
#define LOCK_INTEG_ADMIN_ERR_TIMEOUT   (-21) /* 等待贴卡/指纹/模块超时，不报成功 */
#define LOCK_INTEG_ADMIN_ERR_MODULE    (-22) /* 指纹模块拒绝/校验失败/目标不存在 */
#define LOCK_INTEG_ADMIN_ERR_BUSY      (-23) /* 已有异步管理操作进行中 */

#define LOCK_INTEG_ADMIN_PAGE_NONE 0xFFFFu

typedef struct
{
    uint8_t  active;     /* 1=异步管理操作进行中 */
    uint8_t  op;         /* lock_integ_admin_op_t（active 或最近一次操作） */
    uint8_t  stage;      /* 进度：卡片=1等待贴卡；指纹=2找空闲页 3采集1 4抬指 5采集2 6合并 7保存 8核对 9删除 10删后核对 */
    int      last_rc;    /* 最近一次已结束管理操作的最终结果：0=成功，负值=失败/取消/超时 */
    uint16_t last_page;  /* 最近一次指纹录入/删除操作的目标页号；无则 LOCK_INTEG_ADMIN_PAGE_NONE */
    uint8_t  last_uid[10]; /* 最近一次录卡成功捕获的真实 UID（失败/未录卡时 last_uid_len=0） */
    uint8_t  last_uid_len; /* 4/7/10；0=无 */
} lock_integ_admin_status_t;

/* 联网层只读快照（STAT/PWINFO/CARDS/FPCNT 单一来源；不改变任何裁决/权限状态）。
 * 返回 0=业务已初始化；-1=lock_integ 尚未完成初始化（调用方不得把未就绪当就绪）。 */
typedef struct
{
    uint8_t  state;          /* 协议状态码（docs/04 §4.1）：0 待机/4 已开锁/5 验证失败/8 本地锁定（由 lock_auth 枚举映射） */
    uint16_t cards;          /* 已登记卡数 */
    uint16_t fps;            /* 已登记指纹数 */
    uint32_t pin_bound_user; /* 普通 PIN 归属用户，0=未绑定 */
    /* 管理员口令持久摘要（加盐 PBKDF2，非明文）。admin_set=1 时 Net 层用它校验 AUTH；
     * admin_set=0（旧快照/未改密）→ Net 层回退编译期配对配置。字段定长，便于一次性只读拷贝。 */
    uint8_t  admin_set;
    uint8_t  admin_salt[16];
    uint8_t  admin_salt_len;
    uint8_t  admin_hash[32];
    uint8_t  admin_hash_len;
    uint32_t admin_iter;
} lock_integ_net_snapshot_t;
int lock_integ_net_list(int fp, int cursor, lock_credential_page_t *out);
int lock_integ_net_snapshot(lock_integ_net_snapshot_t *out);

/* 05 认证事件窗口实例（板端 SYNC 回放/实时推送共用同一窗口；不复制、不另存）。 */
lock_event_window_t *lock_integ_event_window(void);
/* Called by the authenticated gateway SYNC adapter, serialized with Input. */
int lock_integ_event_sync_base(uint64_t after_id);
/* 为非认证事件（CARDADD/FPADD 终态事件）预留递增事件号；返回 0 成功，-1 未初始化/耗尽/落盘失败。
 * 与认证事件共用 s_evwin.last_id 高水位，避免事件号冲突/重启复用；不写入认证事件窗口。 */
int lock_integ_event_reserve(uint64_t *id_out);

void lock_integ_admin_status(lock_integ_admin_status_t *out);

/* 同步管理操作：返回 0 成功；负值为 lock_access_rc_t 或 LOCK_INTEG_ADMIN_ERR_*。 */
int lock_integ_admin_pin_set(uint32_t session_id, const char *pin_text, uint32_t user_id);
int lock_integ_admin_user_unbind(uint32_t session_id, uint32_t user_id);
int lock_integ_admin_card_revoke(uint32_t session_id, const uint8_t *uid, uint8_t uid_len);
/* 管理员授权远程开锁：守卫校验 op=7；仅待机且无异步管理操作时受理，经 integ_attempt 走
 * 真实开锁裁决并记事件 method=U；返回 0=已触发开锁（真实动作看 UNLOCK 事件/负载），
 * 否则负值（-8 未授权 / -23 非待机或忙），不伪造成功。 */
int lock_integ_admin_remote_unlock(uint32_t session_id);

/* 异步管理操作：返回 0 已受理（终态查 status.last_rc）；负值为立即拒绝原因。
 * 操作在 Input 任务上下文由 lock_integ_loop 推进；timeout_ms=0 取默认 30000。 */
int lock_integ_admin_card_enroll_begin(uint32_t session_id, uint32_t user_id, uint32_t timeout_ms);
int lock_integ_admin_fp_enroll_begin(uint32_t session_id, uint32_t user_id, uint32_t timeout_ms);
int lock_integ_admin_fp_delete_begin(uint32_t session_id, uint16_t page, uint32_t timeout_ms);
/* 取消进行中的异步操作：终态记 LOCK_INTEG_ADMIN_ERR_CANCELLED，不报成功。 */
void lock_integ_admin_cancel(void);

/*
 * ---- TEMPPW / MODE 板端管理入口（v0.4.0 C 接入；docs/43 §3）----
 *
 * 与 1..7 管理入口一致：必须携带已认证管理会话 session_id，先经守卫校验会话与操作权限
 * （无会话/越权返回 LOCK_ACCESS_ERR_AUTH(-8)）；查询与写入都遵守 docs/04 权限，均在 Input
 * 任务上下文串行执行，避免与认证并发访问 lock_integ 静态状态。
 * 持久化：内存变更后立即整份快照落盘，仅落盘成功才返回 0；失败回滚并返回负值，不报成功。
 *
 * 返回约定：0=成功；>0=TEMPPW 业务状态 lock_pin_temp_status_t（1..9）；<0=lock_access_rc_t
 * 或 LOCK_INTEG_ADMIN_ERR_*。MODE 查询/设置仅返回 0 或负值。
 */

/* MODE PEEK 查询：读当前防窥开关，写入 *enabled（0=关闭，1=开启）；0=成功。 */
int lock_integ_admin_mode_peek_get(uint32_t session_id, int *enabled);
/* MODE PEEK 设置：写防窥开关并落盘，enabled 非 0 视为 1；0=成功，<0=失败（落盘失败回滚）。 */
int lock_integ_admin_mode_peek_set(uint32_t session_id, int enabled);

/* TEMPPW ADD：创建临时码（需可信时间与已绑定随机源，否则拒绝）并落盘。
 * 成功时把生成的 ref（'t'+16 位十六进制）写入 ref_out（ref_cap 需 >= 18）；0=成功。
 * 返回 >0 为 lock_pin_temp_status_t（如 TEMP_FULL=4、DUPLICATE=5/6、RANDOM=8），<0 为存储/授权错误。 */
int lock_integ_admin_temp_add(uint32_t session_id, const char *pin_text,
                              uint32_t expire_sec, uint16_t max_uses,
                              char *ref_out, uint32_t ref_cap);
/* TEMPPW LIST：有效项数量（先按可信时钟清理过期/耗尽项），写入 *count；0=成功。 */
int lock_integ_admin_temp_list(uint32_t session_id, uint16_t *count);
/* TEMPPW 详情：按创建顺序读第 index 项（0..31），写入 ref/expire_sec/max_uses/left；
 * 0=成功；-3=索引越界/不存在；<0 其他错误。绝不回校验值或明文 PIN。 */
int lock_integ_admin_temp_get(uint32_t session_id, uint8_t index, lock_pin_temp_view_t *out);
/* TEMPPW DEL：按 ref 删除并落盘；0=成功，>0 业务状态（含 NOT_FOUND=9），<0 存储错误。 */
int lock_integ_admin_temp_del(uint32_t session_id, const char *ref);
/* TEMPPW CLR：清空全部临时码并落盘（仅清临时码，不动普通码/卡/指纹/防窥设置）；0=成功。 */
int lock_integ_admin_temp_clear(uint32_t session_id);

/* 管理员改密落盘（op15）：携带 search 生成的新 salt/hash/iter（非明文），需已认证会话。
 * 仅改内存+整份快照落盘；失败从旧快照回滚并返回负值，不报成功。0=成功。 */
int lock_integ_admin_cred_store(uint32_t session_id,
    const uint8_t *salt, uint8_t salt_len,
    const uint8_t *hash, uint8_t hash_len, uint32_t iterations);

/* ---- v0.6.0 人员管理（op16..25；docs/04 §3.1）----
 * 授权/返回约定同前：session_id 经守卫校验；写操作立即整份落盘，失败回滚旧快照并返回负值。
 * 返回 0=成功；<0=lock_access_rc_t / LOCK_INTEG_ADMIN_ERR_*（CARD_NF=-10→4，FP_NF=-11→5，
 * NOTFOUND→13，CONFLICT→10，STORE→14，AUTH→8，ARG→7）。 */
#define LOCK_INTEG_ADMIN_NAME_CAP 97u /* 姓名 96 字节 UTF-8 + NUL */

/* USER ADD：user_id 非零且从未分配；初始启用。 */
int lock_integ_admin_user_add(uint32_t session_id, uint32_t user_id, const char *name);
/* USER LIST：写入现存人员总数（含停用，不含已删除）。 */
int lock_integ_admin_user_count(uint32_t session_id, uint16_t *count);
/* USER {userId}：拷贝姓名到 name_out（cap≥97）；不存在返回 NOTFOUND。 */
int lock_integ_admin_user_get(uint32_t session_id, uint32_t user_id,
                              char *name_out, uint32_t cap);
/* USER NEXT：找数值上严格大于 after_user_id 的最小现存编号（0=从头），
 * found 写入 1/0，*out_user_id=0 表示末尾；enabled 0/1。 */
int lock_integ_admin_user_next(uint32_t session_id, uint32_t after_user_id,
                               uint32_t *out_user_id, char *name_out, uint32_t cap,
                               int *out_enabled);
int lock_integ_admin_user_rename(uint32_t session_id, uint32_t user_id, const char *name);
int lock_integ_admin_user_set_enabled(uint32_t session_id, uint32_t user_id, int enabled);
int lock_integ_admin_user_delete(uint32_t session_id, uint32_t user_id);
/* 凭据改绑/显式解绑（user_id=0 表示协议 null）：停用人员绑定保护与落盘失败回滚。 */
int lock_integ_admin_card_bind(uint32_t session_id, const uint8_t *uid, uint8_t uid_len,
                               uint32_t user_id);
int lock_integ_admin_fp_bind(uint32_t session_id, uint16_t page, uint32_t user_id);
int lock_integ_admin_pin_bind(uint32_t session_id, uint32_t user_id);

#endif /* LOCK_INTEG_H */
