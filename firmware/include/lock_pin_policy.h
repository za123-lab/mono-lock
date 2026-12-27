#ifndef LOCK_PIN_POLICY_H
#define LOCK_PIN_POLICY_H

#include <stdint.h>
#include "lock_auth.h"
#include "lock_cred.h"
#include "lock_pin_limits.h"

/*
 * Agent 03：临时密码与虚位密码策略（纯 C，无 HAL / RTOS / 动态分配 / 日志）。
 *
 * 边界与约定（docs/04 §3、§6，docs/27 §4，docs/12）：
 *   - 普通密码与临时码均为 6～12 位 ASCII 数字（每位 0..9），保留前导零；本模块不保存明文。
 *     旧六位凭据继续有效；长度由调用方随凭据传入/快照显式保存。
 *   - 普通码与临时码的校验值生成/比对由调用方注入 lock_pin_verifier_if_t；
 *     正式接入复用 02 的校验库，主机测试只用测试替身与虚构凭据。
 *     校验值只包含不可逆摘要/盐，不含原始数字，也不写入日志。
 *   - ref 由调用方注入随机源生成：'t' + 16 位小写十六进制；只通过 ref 删除。
 *   - 临时项最多 32 条有效项；max_uses 0=不限次，1..255=有限次；left 为剩余次数。
 *   - 时间由调用方注入 lock_pin_clock_t：临时码到期判定为 unix_sec < expire_sec
 *     （严格小于），unix_sec=0 视为未知。trusted=0（未对时/RTC 失效/时间回退）时
 *     拒绝临时码，普通码仍可验证。
 *   - 时钟回退责任：本模块只消费调用方给出的 trusted 标志，不自行记录历史秒或
 *     检测时间回退。01 在 HELLO/TIME 对时、RTC 失效或检测到 unixSec 异常回退时
 *     必须传 trusted=0。trusted=0 的单测只证明“失信输入拒绝临时码”，不代表本模块
 *     已完成自动回退检测；真实回退检测与整机联调由 01 负责。
 *   - 虚位密码默认关闭（init 传 0）；开启且输入长度大于已存普通码实际长度且不超过
 *     16 位时，仅对普通码按真实长度做连续窗口比较，绝不对临时码做子串匹配。
 *     临时码须完整精确匹配（6～12 位）。一次提交最多产生一个结果/一次失败。
 *   - 认证前先检查 lock_auth 的本地锁定与开锁窗口：锁定中或窗口内不匹配密码。
 *     本模块不修改 lock_auth，也不发开锁通知；由 01 根据返回结果调用 lock_auth。
 *
 * 与 01 公共头 lock_iface.h 的声明兼容：
 *   - lock_iface.h 直接 include 本头作为临时码/虚位声明的唯一来源，不再重复声明同名
 *     类型/函数；本头使用具名标签 `struct lock_pin_policy`（与 01 前向声明/别名一致）；
 *   - lock_pin_policy_init(p, peek_default) 与 01 公共签名一致；校验器/随机源注入由
 *     lock_pin_policy_bind_ifaces() 在 init 之后调用；
 *   - lock_pin_policy_set_peek / get_peek / peek 与 01 调用兼容；
 *   - 01 集成层（lock_integ / 命令适配）直接调用本头的
 *     authorize/temp_add/count+get/temp_del/temp_clear/confirm_use/export/import，
 *     并传入时间、lock_auth 与注入接口；不要另写第二套匹配逻辑。
 *
 * 与 02 统一完整策略快照持久化（不得退化为仅保存 ref 与 left）：
 *   - 02 的 lock_access_policy_snapshot_t 与本头 lock_pin_policy_snapshot_t 字段一一对应
 *     （peek_enabled、count、每条 ref / expire_sec / max_uses / left / verifier），
 *     02 必须按完整快照落盘（LA1 的 PK 与 TR 行含 verifier/expire_sec/max_uses/left），
 *     01 通过 lock_access_policy_store()/load() 按字段桥接；不得只存 ref+left。
 *   - 启动恢复：02 读回完整快照 → 01 桥接为 lock_pin_policy_snapshot_t →
 *     lock_pin_policy_import() 全量校验后原子替换；失败不得启用默认或半截策略。
 *   - 管理侧新增、删除、清空、耗尽、过期清理、虚位设置变更都必须同步落盘完整快照：
 *     变更后由 02 lock_access_policy_store() 原子保存并在写失败时回滚；01 随后 import
 *     恢复/确认。import 失败不得改内存。02 侧校验应与本头 snapshot_validate 一致：
 *     拒绝 peek>1、count>32、重复/非法 ref、expire_sec==0、有限项 left==0 或 left>
 *     max_uses、不限项 left!=0。
 *   - 有限次数临时码授权顺序（01/02 协调，先保存成功，再确认扣次，最后授权）：
 *       1) lock_pin_policy_authorize() 返回 LOCK_PIN_AUTH_TEMP_FINITE 与待扣结果
 *          （ref、left_before、left_after），此时内存 left 尚未变化；
 *       2) 01 调 02 的 lock_access_temp_consume(ref, left_before, left_after)
 *          （不依赖管理员在线；02 校验当前项余量==left_before，更新余量/耗尽项从完整
 *          策略中移除，并把完整快照原子落盘）。若走通用持久化接口，则用
 *          lock_pin_policy_export(p, &pending, &snap) 取得“已扣后”的完整快照
 *          （left_after==0 时该有限项已从快照移除）交 02 原子保存/桥接，禁止只写 ref+left；
 *       3) 保存失败立即停止：不调用 confirm_use、不调用 lock_auth_attempt 成功、
 *          不发 T 开锁事件；内存余量与磁盘旧快照保持原值；
 *       4) 保存成功后调用 lock_pin_policy_confirm_use(p, &pending) 落地内存扣减/删除；
 *       5) 确认成功后才调用 lock_auth_attempt(..., 1, now) 授权并发出 T 开锁事件。
 *     禁止先 confirm/授权再保存，也禁止以内存快照复制代替 02 的真实文件落盘与重启验证。
 *   - 本头的 lock_pin_policy_snapshot_encode()/decode()（`LP1`）是 03 独立主机测试与
 *     可选适配用的完整快照文本（含全部字段，不含明文）；02 联合持久化仍以
 *     lock_access_policy_store/load 的完整 LA1 快照为准，两者字段语义必须一致。
 *   - 耗尽项与不限次语义（禁止混淆）：
 *       有限次（max_uses!=0）left 减到 0 即耗尽，立即从内存与持久化快照中删除，
 *       重启后也不存在；有效有限项必有 1 <= left <= max_uses。
 *       不限次（max_uses==0）的 left 恒为 0，0 表示“不限”而不是耗尽；
 *       该记录持续有效直至过期或被删除，快照/导入/导出/prune 都必须保留它。
 *       只读视图：max_uses==0 && left==0 = 有效不限；有限有效项 left>=1；
 *       “max_uses!=0 && left==0”属于非法/耗尽快照，import/decode 必须拒绝。
 */

#define LOCK_PIN_POLICY_TEMP_MAX    32u
#define LOCK_PIN_POLICY_INPUT_MAX   LOCK_PIN_INPUT_MAX
#define LOCK_PIN_POLICY_REF_CHARS   17u  /* 't' + 16 个十六进制字符 */
#define LOCK_PIN_POLICY_VERIFIER_BYTES 32u
#define LOCK_PIN_POLICY_SNAPSHOT_MAX_BYTES 8192u /* encode 文本上限（含结尾 NUL） */

typedef struct
{
    uint8_t bytes[LOCK_PIN_POLICY_VERIFIER_BYTES];
} lock_pin_verifier_t;

/* generate: 由实际长度 digits 生成本模块保存的校验值，成功返回 1，失败返回 0。
 * verify:   按实际长度比对数字与校验值，匹配返回 1，否则返回 0。 */
typedef struct
{
    void *ctx;
    int (*generate)(void *ctx, const uint8_t *digits, uint8_t len,
                    lock_pin_verifier_t *out);
    int (*verify)(void *ctx, const lock_pin_verifier_t *verifier,
                  const uint8_t *digits, uint8_t len);
} lock_pin_verifier_if_t;

/* fill: 用随机字节填满 out[0..len)，成功返回 1，失败返回 0。 */
typedef struct
{
    void *ctx;
    int (*fill)(void *ctx, uint8_t *out, uint32_t len);
} lock_pin_random_if_t;

typedef struct
{
    uint32_t unix_sec; /* Unix 秒；0 视为不可用 */
    uint8_t  trusted;  /* 1=已对时且未检测到回退；0=未对时/回退/时间失效 */
} lock_pin_clock_t;

/* 02 持久化用固定宽度记录（不要直接按 C struct 内存落盘）。 */
typedef struct
{
    char ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    uint32_t expire_sec;
    uint8_t  max_uses; /* 0=不限，1..255=有限 */
    uint8_t  left;     /* 不限固定为 0；有限为剩余次数（1..max_uses） */
    uint8_t  pin_len;  /* 临时码实际长度 6..12（LP1 旧记录按 6 解释） */
    lock_pin_verifier_t verifier;
} lock_pin_temp_record_t;

/* 01/网页列表用的只读视图（不含校验值）。 */
typedef struct
{
    char ref[LOCK_PIN_POLICY_REF_CHARS + 1u];
    uint32_t expire_sec;
    uint8_t  max_uses;
    uint8_t  left;
} lock_pin_temp_view_t;

typedef struct
{
    uint8_t peek_enabled; /* 0=关闭（默认），1=开启 */
    uint8_t count;        /* 0..32 */
    lock_pin_temp_record_t items[LOCK_PIN_POLICY_TEMP_MAX];
} lock_pin_policy_snapshot_t;

/* 具名标签：与 01 lock_iface.h 的 `struct lock_pin_policy` 前向声明兼容。 */
typedef struct lock_pin_policy lock_pin_policy_t;

struct lock_pin_policy
{
    lock_pin_verifier_if_t verifier;
    lock_pin_random_if_t random;
    uint8_t peek_enabled;
    uint8_t count;
    lock_pin_temp_record_t items[LOCK_PIN_POLICY_TEMP_MAX];
};

typedef enum
{
    LOCK_PIN_TEMP_OK = 0,
    LOCK_PIN_TEMP_ERR_PARAM = 1,             /* 格式/参数非法（协议 7） */
    LOCK_PIN_TEMP_ERR_TIME = 2,              /* 未对时/回退，拒绝 ADD（协议 7） */
    LOCK_PIN_TEMP_ERR_EXPIRED = 3,           /* expireSec <= 当前秒（协议 7） */
    LOCK_PIN_TEMP_ERR_FULL = 4,              /* 有效项已满 32（协议 12） */
    LOCK_PIN_TEMP_ERR_DUPLICATE_NORMAL = 5,  /* 与普通密码重复（协议 10） */
    LOCK_PIN_TEMP_ERR_DUPLICATE_TEMP = 6,    /* 与有效临时码重复（协议 10） */
    LOCK_PIN_TEMP_ERR_VERIFIER = 7,          /* 校验值生成/比对不可用 */
    LOCK_PIN_TEMP_ERR_RANDOM = 8,            /* 随机源失败/无法生成唯一 ref */
    LOCK_PIN_TEMP_ERR_NOT_FOUND = 9          /* ref 不存在（协议 4） */
} lock_pin_temp_status_t;

typedef enum
{
    LOCK_PIN_AUTH_NORMAL = 0,          /* 普通密码命中（方法 P，精确 6 位或虚位窗口） */
    LOCK_PIN_AUTH_TEMP_UNLIMITED = 1,  /* 不限次临时码命中（方法 T，可直接授权） */
    LOCK_PIN_AUTH_TEMP_FINITE = 2,     /* 有限次临时码命中（方法 T，先保存再 confirm） */
    LOCK_PIN_AUTH_IGNORED_UNLOCKED = 3,/* 开锁窗口内：不匹配、不续期、不计失败 */
    LOCK_PIN_AUTH_IGNORED_LOCKED = 4,  /* 本地锁定中：不匹配、不增加失败计数 */
    LOCK_PIN_AUTH_DENIED = 5           /* 认证失败：一次提交只计一次失败 */
} lock_pin_auth_decision_t;

typedef enum
{
    LOCK_PIN_DENY_NONE = 0,
    LOCK_PIN_DENY_BAD_INPUT = 1,       /* 空串/非数字/超过 16 位 */
    LOCK_PIN_DENY_NO_MATCH = 2,
    LOCK_PIN_DENY_PEEK_DISABLED = 3,   /* 7..16 位但虚位关闭 */
    LOCK_PIN_DENY_TEMP_TIME_UNTRUSTED = 4,
    LOCK_PIN_DENY_TEMP_EXPIRED = 5,
    LOCK_PIN_DENY_TEMP_EXHAUSTED = 6,
    LOCK_PIN_DENY_VERIFIER = 7         /* 校验回调不可用 */
} lock_pin_deny_reason_t;

typedef struct
{
    lock_pin_auth_decision_t decision;
    lock_pin_deny_reason_t   deny_reason;
    uint8_t peek_used;   /* 1=7..16 位连续窗口命中普通码 */
    char ref[LOCK_PIN_POLICY_REF_CHARS + 1u]; /* TEMP_* 命中项 ref */
    uint8_t left_before; /* TEMP_FINITE 待扣前余量 */
    uint8_t left_after;  /* TEMP_FINITE 待扣后余量（保存成功并 confirm 后生效） */
} lock_pin_auth_result_t;

/* 初始化：清空临时项与注入接口；peek_default=0 为默认关闭（docs/27 §4），
 * 非 0 为显式开启；已存设置通过 import 恢复优先。
 * 与 01 lock_iface.h 的 lock_pin_policy_init(p, peek_default) 签名一致。 */
void lock_pin_policy_init(lock_pin_policy_t *p, int peek_default);

/* 注入/替换校验器与随机源（init 之后调用；正式实装必须提供两者）。
 * 可在 import 之前或之后调用；只改回调，不改策略数据。NULL 表示清除该项。 */
void lock_pin_policy_bind_ifaces(lock_pin_policy_t *p,
                                 const lock_pin_verifier_if_t *verifier,
                                 const lock_pin_random_if_t *random);

/* 导出当前状态或包含待扣余量的状态（pending 可为 NULL）。
 * pending 非 NULL 时须为 TEMP_FINITE 且 ref/left_before 与当前项一致，否则返回 0。
 * left_after==0 的有限项在导出快照中移除；不限次项 max_uses=0/left=0 保留。
 * 输出不包含明文密码。返回 1 成功，0 失败。 */
int lock_pin_policy_export(const lock_pin_policy_t *p,
                           const lock_pin_auth_result_t *pending,
                           lock_pin_policy_snapshot_t *out);

/* 从 02 完整快照恢复：全量校验后原子替换；失败不改动原状态。
 * 校验 peek 0/1、count<=32、ref 格式与唯一、expireSec>0、
 * 有限项 1<=left<=max_uses、不限项 left==0。 */
int lock_pin_policy_import(lock_pin_policy_t *p,
                           const lock_pin_policy_snapshot_t *snap);

/* 校验快照字段与耗尽/不限语义，返回 1 合法、0 非法。 */
int lock_pin_policy_snapshot_validate(const lock_pin_policy_snapshot_t *snap);

/* 02 文本持久化编解码（格式 `LP1`，逐字段，LF；`R <ref> <expire> <max> <left> <64hex>`）。
 * encode：cap 含结尾 NUL，成功写 NUL 并返回 1，out_len 可为 NULL。
 * decode：按 len 解析并全量校验，成功返回 1；失败返回 0 且不改 *out。 */
int lock_pin_policy_snapshot_encode(const lock_pin_policy_snapshot_t *snap,
                                    char *buf, uint32_t cap, uint32_t *out_len);
int lock_pin_policy_snapshot_decode(lock_pin_policy_snapshot_t *out,
                                    const char *buf, uint32_t len);

/* 虚位开关：默认 0=关闭；已存设置通过 import 恢复优先。
 * set 成功返回 0，p==NULL 返回 -1（数值与 lock_iface 状态一致）。
 * get_peek 与 lock_iface.h 同名同签名；peek 为等价布尔别名。 */
int lock_pin_policy_set_peek(lock_pin_policy_t *p, int enabled);
int lock_pin_policy_get_peek(const lock_pin_policy_t *p);
int lock_pin_policy_peek(const lock_pin_policy_t *p);

/* 清理：有限次数已用完项始终移除；时间可信时同时移除已到期项。
 * 不限次项 (max_uses==0,left==0) 只要未到期就保留。返回移除条数。 */
uint8_t lock_pin_policy_prune(lock_pin_policy_t *p, const lock_pin_clock_t *clock);

/* 有效项数量与按创建顺序取视图（0..31）。调用列表前应先 prune。 */
uint8_t lock_pin_policy_count(const lock_pin_policy_t *p);
int lock_pin_policy_get(const lock_pin_policy_t *p, uint8_t index,
                        lock_pin_temp_view_t *out);

/* 创建临时码（对应 TEMPPW ADD）。
 * 要求 clock 可信、expire_sec > clock->unix_sec、pin 为 6～12 位数字、max_uses<=255。
 * normal_verifier 必须提供（用于拒绝与普通码重复或包含完整普通码的临时码）；
 * normal_len 为普通码实际长度（6～12；未配置普通码时可由调用方传 0 且 normal_verifier 全零）。
 * 包含关系无论防窥是否开启都必须检查。created 可为 NULL。成功后由 01/02 同步落盘完整快照。 */
lock_pin_temp_status_t lock_pin_policy_temp_add(
    lock_pin_policy_t *p,
    const uint8_t *pin_digits, uint8_t pin_len,
    uint32_t expire_sec, uint16_t max_uses,
    const lock_pin_clock_t *clock,
    const lock_pin_verifier_t *normal_verifier, uint8_t normal_len,
    lock_pin_temp_view_t *created);

/* 按 ref 删除/清空（对应 TEMPPW DEL / CLR），绝不按 PIN 查询/删除。
 * 成功后由 01/02 同步落盘完整快照。 */
lock_pin_temp_status_t lock_pin_policy_temp_del(lock_pin_policy_t *p,
                                                const char *ref);
void lock_pin_policy_temp_clear(lock_pin_policy_t *p);

/* 认证一次提交（01 在 key_input SUBMIT 后调用，先检查本地锁定/开锁窗口）。
 * digits 为 0..9 的数组，len 为 1..16。normal_verifier 为普通码校验值，NULL 表示
 * 未配置普通码；normal_len 为普通码实际长度（6～12，未配置可传 0）。
 * clock 为 01 的日历时间与可信标志（回退/未对时/RTC 失效时 trusted=0）。
 * auth 可为 NULL（不检查本地状态）；通常传 01 的 lock_auth_t*。
 * 返回 decision；out 写入完整结果（out 不可为 NULL）。本函数不修改 lock_auth、
 * 不扣减临时码余量。顺序：先普通码精确匹配（不依赖临时码时钟），再临时码精确匹配
 * （按各自实际长度），最后仅在防窥开启且输入长度大于普通码长度且不超过 16 位时，对
 * 普通码按真实长度做连续窗口匹配；临时码永不做窗口匹配。已识别但失效/耗尽/时钟失信
 * 的临时码直接拒绝，不回退到防窥。一次提交只返回一次结果。 */
lock_pin_auth_decision_t lock_pin_policy_authorize(
    lock_pin_policy_t *p,
    const uint8_t *digits, uint8_t len,
    const lock_pin_verifier_t *normal_verifier, uint8_t normal_len,
    const lock_pin_clock_t *clock,
    const lock_auth_t *auth,
    uint32_t now_ms,
    lock_pin_auth_result_t *out);

/* 02 完整快照保存成功后确认有限次临时码扣减：校验 pending 与当前项，
 * left--，减到 0 立即删除；返回 1=已扣减，0=待扣项已变化/不存在（不得授权）。
 * 不限次项无需 confirm，调用必返回 0。 */
int lock_pin_policy_confirm_use(lock_pin_policy_t *p,
                                const lock_pin_auth_result_t *pending);

#endif /* LOCK_PIN_POLICY_H */
