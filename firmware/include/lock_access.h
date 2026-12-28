#ifndef LOCK_ACCESS_H
#define LOCK_ACCESS_H

#include <stdint.h>
#include "lock_pin_limits.h"

/*
 * lock_access — 人员权限、动态凭据、临时码策略与模拟持久化（纯 C，无 HAL / RTOS / 动态分配）。
 *
 * 归属与边界（docs/27 §3、§8、§2.5）：
 *   - Agent 02 独占本文件与 lock_access.c，以及主机存储适配器 firmware/test/host/sim_store.*；
 *   - 只做「人员 / 卡 / 指纹页号 / 普通 PIN 归属 / 临时码策略 / 事件游标」的纯业务模型与
 *     序列化，不碰硬件、不驱动指纹、不裁决开锁；开锁仍由 lock_auth + lock_integ 负责；
 *   - 默认固件构建不引用本模块（实现用 LOCK_INTEG / LOCK_ACCESS_HOST_TEST / LOCK_ACCESS_INTEG
 *     任一宏启用）；板端持久化（EEPROM/Flash）不在本期，仅模拟服务正常重启。
 *
 * 与 01 公共契约（lock_iface.h）的对接：
 *   - 类型 lock_access_t 为具名不透明结构 struct lock_access，可与 lock_iface.h 的
 *     `typedef struct lock_access lock_access_t;` 共存（C11 允许重复 typedef）。
 *   - 本模块的错误码数值与 lock_iface_status_t 对齐（OK=0/ARG=-1/FULL=-2/NF=-3/CONFLICT=-4/
 *     IO=-5/STATE=-6/TIME=-7）；另加 AUTH=-8（未登录管理）、FORMAT=-9（快照格式错误）为扩展。
 *   - 存储采用「注入 lock_access_store_t」方式（见下），符合 lock_iface.h「保留存储注入」建议；
 *     01 只需在 lock_iface 中声明 lock_access_admin_set_online 及本扩展接口。
 *
 * 语义要点：
 *   - 人员编号 userId 由网关分配（1..4294967295，0 保留），永不复用；删除人员回收存储槽位，
 *     但编号进入 used_ids 历史，之后不可再分配。姓名允许相同。
 *   - 「删除人员」(USER DEL) 只解绑并回收槽位：卡/指纹/PIN 凭据本体保留、归属清空；删除后原卡
 *     仍可开锁但无归属（docs/04 §3 USER DEL）。
 *   - 「撤销通行」(revoke) 逐项删除该人员名下卡与指纹凭据本体；若绑定普通 PIN，视为需管理员
 *     改密（SETPW），未改密返回 ERR_STATE，不算已撤权。
 *   - 不保存明文 PIN / 指纹模板 / 管理员口令 / 会话令牌：PIN 仅存加盐摘要；指纹仅页号+归属；
 *     临时码仅存不可逆校验值 verifier；管理登录态 admin_online 不序列化。
 *   - init 严格区分存储结果：仅「快照确实不存在」时装载演示数据；路径错误 / 读取失败 /
 *     版本或格式错误一律返回失败且不启用默认凭据。
 *   - 写失败保留旧快照：采用写临时副本再原子替换，替换失败绝不删除旧文件。
 */

/* ---- 容量（演示/主机侧上限；板端实际容量以资源单独报告）---- */
#define LOCK_ACCESS_MAX_PERSONS  32u     /* 演示人数上限（删除回收槽位） */
#define LOCK_ACCESS_MAX_CARDS    256u    /* docs/04 §3 卡数 0..256 */
#define LOCK_ACCESS_MAX_FPS      256u    /* 演示指纹页上限 */
#define LOCK_ACCESS_MAX_TEMPS    32u     /* docs/04 TEMPPW 最多 32 个有效项 */
#define LOCK_ACCESS_MAX_USED_IDS 512u    /* 已分配 userId 历史（防复用），演示规模 */
#define LOCK_ACCESS_NAME_BYTES   96u     /* 姓名 UTF-8 字节上限（≤24 码点，最宽 96 字节） */
#define LOCK_ACCESS_NAME_POINTS  24u     /* 姓名码点上限（docs/04 §31） */
#define LOCK_ACCESS_PIN_LEN      LOCK_PIN_DEFAULT_LEN /* 兼容旧名：默认/旧快照六位；实际长度见 pin_len */
#define LOCK_ACCESS_UID_MAX      10u     /* UID 4/7/10 字节（docs/04 §2） */
#define LOCK_ACCESS_PIN_SALT_LEN 4u
#define LOCK_ACCESS_PIN_DIGEST_LEN 8u
/* 管理员口令摘要（PBKDF2-HMAC-SHA256）：盐 16B / 摘要 32B。独立于普通 PIN（PS/PD）。 */
#define LOCK_ACCESS_ADMIN_SALT_LEN 16u
#define LOCK_ACCESS_ADMIN_HASH_LEN 32u
#define LOCK_ACCESS_TEMP_REF_LEN 17u     /* ref = 't' + 16 位小写十六进制（docs/04 §3） */
#define LOCK_ACCESS_VERIFIER_BYTES 32u   /* 对齐 03 lock_pin_verifier_t.bytes */
#ifndef LOCK_ACCESS_SNAPSHOT_MAX
#if defined(LOCK_ACCESS_INTEG) && !defined(LOCK_ACCESS_HOST_TEST)
/* 板端：W25Q 隔离区数据区 4096 B（帧载荷上限 4080 B），与持久层容量对齐；
 * 原 64 KiB 主机缓冲在 F407ZE 上挤占网络/TLS 预算，板端裁剪为 4 KiB（需 02 复核）。 */
#define LOCK_ACCESS_SNAPSHOT_MAX 4096u
#else
#define LOCK_ACCESS_SNAPSHOT_MAX 65536u  /* 序列化文本缓冲上限（主机侧） */
#endif
#endif

/* ---- 返回码（数值与 lock_iface_status_t 对齐）---- */
typedef enum
{
    LOCK_ACCESS_OK = 0,
    LOCK_ACCESS_ERR_ARG = -1,       /* 非法参数 */
    LOCK_ACCESS_ERR_FULL = -2,      /* 容量已满 */
    LOCK_ACCESS_ERR_NOTFOUND = -3,  /* 目标不存在 */
    LOCK_ACCESS_ERR_CONFLICT = -4,  /* 冲突：重号 / 重复凭据 */
    LOCK_ACCESS_ERR_STORE = -5,     /* 持久化读写失败（= lock_iface IO） */
    LOCK_ACCESS_ERR_STATE = -6,     /* 状态不允许（= lock_iface STATE） */
    LOCK_ACCESS_ERR_TIME = -7,      /* 时间不可信 / 过期（= lock_iface TIME） */
    LOCK_ACCESS_ERR_AUTH = -8,      /* 未登录管理（本模块扩展） */
    LOCK_ACCESS_ERR_FORMAT = -9,    /* 快照版本/完整性/记录非法（本模块扩展） */
    LOCK_ACCESS_ERR_CARD_NF = -10,  /* 卡片不存在（CARDBIND 协议码 4） */
    LOCK_ACCESS_ERR_FP_NF = -11     /* 指纹页不存在（FPBIND 协议码 5） */
} lock_access_rc_t;

/* ---- 存储后端接口（由 sim_store 或板端实现注入）---- */
typedef struct lock_access_store
{
    /* 读回整份快照。
     *   0 = 成功（*out_len 为字节数，且 buf 以 '\0' 结尾）；
     *   1 = 快照确实不存在（首次启动，可装载演示数据）；
     *  <0 = 路径错误 / 读取失败（不得装载演示数据）。 */
    int (*read)(void *ctx, char *buf, uint32_t cap, uint32_t *out_len);
    /* 原子写入整份快照（临时副本 + rename）。0 = 成功，<0 = 失败（旧快照保持不变）。 */
    int (*write)(void *ctx, const char *buf, uint32_t len);
    void *ctx;
} lock_access_store_t;

#define LOCK_ACCESS_STORE_OK        0
#define LOCK_ACCESS_STORE_NOTFOUND  1
#define LOCK_ACCESS_STORE_ERR      (-1)

/* ---- 数据记录（透明结构，便于主机测试直接观测）---- */

typedef enum
{
    LOCK_ACCESS_PERSON_ACTIVE = 0,   /* 启用：唯一可授权状态 */
    LOCK_ACCESS_PERSON_DELETED = 1,  /* 预留；删除时直接回收槽位，一般不再出现 */
    LOCK_ACCESS_PERSON_DISABLED = 2  /* 停用（v0.6.0）：保留绑定，全部关联凭据禁止开锁 */
} lock_access_person_status_t;

typedef struct
{
    uint32_t user_id;
    uint8_t  status;                 /* lock_access_person_status_t */
    char     name[LOCK_ACCESS_NAME_BYTES + 1u];
} lock_access_person_t;

typedef struct
{
    uint8_t  uid[LOCK_ACCESS_UID_MAX];
    uint8_t  uid_len;
    uint32_t user_id;                /* 0 = 未绑定 */
} lock_access_card_t;

typedef struct
{
    uint16_t page;                   /* 指纹页号 0..999 */
    uint32_t user_id;                /* 0 = 未绑定 */
} lock_access_fp_t;

/* 与 03 lock_pin_policy.h 的 lock_pin_temp_record_t 字段一一对应（01 负责按字段桥接）。 */
typedef struct
{
    char     ref[LOCK_ACCESS_TEMP_REF_LEN + 1u]; /* 't'+16 位小写十六进制 */
    uint32_t expire_sec;             /* 截止 Unix 秒（0=不限） */
    uint8_t  max_uses;               /* 0=不限，1..255=有限 */
    uint8_t  left;                   /* 不限固定 0；有限为剩余次数 */
    uint8_t  pin_len;                /* 临时码实际长度 6～12（LA1 旧记录按 6 解释） */
    uint8_t  verifier[LOCK_ACCESS_VERIFIER_BYTES]; /* 不可逆校验值（禁明文） */
} lock_access_temp_record_t;

/* 与 03 lock_pin_policy_snapshot_t 字段一一对应。 */
typedef struct
{
    uint8_t peek_enabled;            /* 防窥（虚位）开关 0/1 */
    uint8_t count;                   /* 0..32 */
    lock_access_temp_record_t items[LOCK_ACCESS_MAX_TEMPS];
} lock_access_policy_snapshot_t;

struct lock_access
{
    uint32_t next_user_id;           /* 本地分配高水位（网关场景改用 user_add_with_id） */
    uint64_t event_cursor;           /* 接收端已提交游标：与 05 lock_sequence_t(uint64) 对齐，禁止截断 */
    uint64_t event_last_id;          /* 设备事件分配高水位（05 export；与 event_cursor 语义不同） */
    uint64_t event_evicted_through;  /* 设备已淘汰最大事件号（0=无淘汰） */
    uint32_t pin_bound_user;         /* 普通 PIN 归属，0=未绑定（PWINFO） */
    uint8_t  pin_salt[LOCK_ACCESS_PIN_SALT_LEN];
    uint8_t  pin_digest[LOCK_ACCESS_PIN_DIGEST_LEN];
    uint8_t  pin_len;                /* 普通 PIN 实际长度 6～12（LA1 旧快照按 6，未设置也保持 6） */
    uint8_t  pin_set;
    /* 管理员口令摘要（加盐 PBKDF2-HMAC-SHA256，绝不存明文）。admin_set=1 表示已在本快照持久化；
     * admin_set=0 表示快照无该记录（旧快照/未改密）：上层 AUTH 回退编译期配对配置。 */
    uint8_t  admin_set;
    uint8_t  admin_salt[LOCK_ACCESS_ADMIN_SALT_LEN];
    uint8_t  admin_hash[LOCK_ACCESS_ADMIN_HASH_LEN];
    uint32_t admin_iter;
    uint8_t  admin_online;           /* 内存态，不序列化 */
    uint8_t  persistent;             /* 1=持久模式（init 时 store!=NULL）；0=显式内存演示 */
    uint8_t  peek_enabled;           /* 防窥开关（随临时策略持久化） */

    uint16_t person_count;
    uint16_t card_count;
    uint16_t fp_count;
    uint16_t policy_count;
    uint16_t used_count;

    const lock_access_store_t *store;

    lock_access_person_t persons[LOCK_ACCESS_MAX_PERSONS];
    lock_access_card_t   cards[LOCK_ACCESS_MAX_CARDS];
    lock_access_fp_t     fps[LOCK_ACCESS_MAX_FPS];
    lock_access_temp_record_t policy[LOCK_ACCESS_MAX_TEMPS];
    uint32_t used_ids[LOCK_ACCESS_MAX_USED_IDS];
};

typedef struct lock_access lock_access_t;

/* ---- 生命周期与持久化 ---- */

/* 初始化：清空后用 store 加载。
 *  - store 为 NULL：纯内存演示数据（仅供测试）；
 *  - store 非 NULL 但 read 缺失：持久模式后端不完整 → 返回 ERR_STORE（绝不静默装演示）；
 *  - read 返回 NOTFOUND：快照确实不存在 → 装载演示数据；
 *  - read 返回 OK 但版本/格式/完整性错误：返回 ERR_FORMAT，acc 保持空（不启用默认凭据）；
 *  - read 返回 <0（路径错误/读取失败）：返回 ERR_STORE，acc 保持空。 */
lock_access_rc_t lock_access_init(lock_access_t *acc, const lock_access_store_t *store);

/* 重新从 store 加载（等价于保留 store 的 init，供 01 的 load 语义）。 */
lock_access_rc_t lock_access_load(lock_access_t *acc);

/* 序列化当前状态并原子写入 store。
 *  - 显式内存演示（init 时 store==NULL，persistent=0）：无后端，直接返回 OK（保留原行为）；
 *  - 持久模式（persistent=1）：store 或 write 缺失、或写失败 → 返回 ERR_STORE（绝不假成功，
 *    不让上层把未落盘的签发/核销当成功；03 必须检查该返回值，-5 时不授权有限码）。
 * 写失败时旧快照保留。 */
lock_access_rc_t lock_access_flush(lock_access_t *acc);
/* lock_iface 别名（const）：save == flush。 */
lock_access_rc_t lock_access_save(const lock_access_t *acc);

/* 是否持久模式（init 时注入了 store!=NULL）。01/03 据此区分「显式内存演示」与「必须落盘成功」。 */
int lock_access_persistent_mode(const lock_access_t *acc);

/* 序列化/反序列化（供测试与上层自定义落盘）。cap 不足/格式错误返回 ERR_ARG/ERR_FORMAT。 */
lock_access_rc_t lock_access_serialize(const lock_access_t *acc, char *buf,
                                       uint32_t cap, uint32_t *out_len);
lock_access_rc_t lock_access_deserialize(lock_access_t *acc, const char *buf, uint32_t len);

/* ---- 管理登录态（不落盘、不含令牌）---- */
void lock_access_admin_set_online(lock_access_t *acc, int online);
int  lock_access_admin_is_online(const lock_access_t *acc);

/* ---- 人员管理 ---- */

/* 新建人员，只填姓名（允许重名），由本模块本地分配下一个 userId。需已登录。 */
lock_access_rc_t lock_access_user_add(lock_access_t *acc, const char *name, uint32_t *out_user_id);
/* 新建人员，userId 由网关指定（唯一分配端）。校验：非 0、未在历史/占用、容量足够。需已登录。 */
lock_access_rc_t lock_access_user_add_with_id(lock_access_t *acc, uint32_t user_id,
                                              const char *name);

/* 删除人员（USER DEL）：仅解绑 + 回收存储槽位；编号进入历史不可复用。需已登录。
 * 停用人员禁止删除/解绑其凭据，返回 CONFLICT（协议码 10）。 */
lock_access_rc_t lock_access_user_delete(lock_access_t *acc, uint32_t user_id);
/* 改名（需已登录；启用/停用人员可改，不存在或已删除返回 NOTFOUND）。 */
lock_access_rc_t lock_access_user_rename(lock_access_t *acc, uint32_t user_id, const char *name);
/* 停用/重新启用（需已登录；enabled 非 0 置 ACTIVE，0 置 DISABLED）。同值也返回 OK。 */
lock_access_rc_t lock_access_user_set_enabled(lock_access_t *acc, uint32_t user_id, int enabled);
/* lock_iface 别名。 */
lock_access_rc_t lock_access_user_del(lock_access_t *acc, uint32_t user_id);

/* 撤销通行（revoke）：逐项删除卡/指纹本体；绑定普通 PIN 时 *out_pin_needs_reset=1 且返回 ERR_STATE。 */
lock_access_rc_t lock_access_user_revoke(lock_access_t *acc, uint32_t user_id,
                                         uint16_t *out_removed, int *out_pin_needs_reset);

int  lock_access_user_exists(const lock_access_t *acc, uint32_t user_id);
uint16_t lock_access_user_count(const lock_access_t *acc);
const lock_access_person_t *lock_access_user_at(const lock_access_t *acc, uint16_t index);
const lock_access_person_t *lock_access_user_find(const lock_access_t *acc, uint32_t user_id);
/* 拷贝姓名到 buf（cap 为缓冲容量，写入含终止符）；返回 0 成功，负值为错误。 */
lock_access_rc_t lock_access_user_name(const lock_access_t *acc, uint32_t user_id,
                                       char *buf, uint8_t cap);

/* ---- 卡片凭据 ---- */
lock_access_rc_t lock_access_card_add(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len,
                                      uint32_t user_id);
/* 改绑/解绑卡片（v0.6.0）：user_id=0 为显式解绑；卡片不存在返回 CARD_NF；
 * 目标人员不存在返回 NOTFOUND、停用返回 CONFLICT；当前归属为停用人员时禁止解绑/改绑（CONFLICT）。 */
lock_access_rc_t lock_access_card_bind(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len,
                                       uint32_t user_id);
lock_access_rc_t lock_access_card_remove(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len);
lock_access_rc_t lock_access_card_clear(lock_access_t *acc);
int lock_access_card_lookup(const lock_access_t *acc, const uint8_t *uid, uint8_t uid_len,
                            uint32_t *out_user_id);
int lock_access_card_authorize(const lock_access_t *acc, const uint8_t *uid, uint8_t uid_len);
uint16_t lock_access_card_count(const lock_access_t *acc);
const lock_access_card_t *lock_access_card_at(const lock_access_t *acc, uint16_t index);

/* lock_iface 别名：bind_card = 卡存在则改绑、否则新增；unbind_card = 删本体(撤权)；user_by_card = 反查。 */
lock_access_rc_t lock_access_bind_card(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len,
                                       uint32_t user_id);
lock_access_rc_t lock_access_unbind_card(lock_access_t *acc, const uint8_t *uid, uint8_t uid_len);
lock_access_rc_t lock_access_user_by_card(const lock_access_t *acc, const uint8_t *uid,
                                          uint8_t uid_len, uint32_t *out_user_id);

/* ---- 指纹页号凭据 ---- */
lock_access_rc_t lock_access_fp_add(lock_access_t *acc, uint16_t page, uint32_t user_id);
/* 改绑/解绑指纹页（v0.6.0）：user_id=0 为显式解绑；页不存在返回 FP_NF；
 * 目标人员不存在返回 NOTFOUND、停用返回 CONFLICT；当前归属为停用人员时禁止解绑/改绑（CONFLICT）。 */
lock_access_rc_t lock_access_fp_bind(lock_access_t *acc, uint16_t page, uint32_t user_id);
lock_access_rc_t lock_access_fp_remove(lock_access_t *acc, uint16_t page);
lock_access_rc_t lock_access_fp_clear(lock_access_t *acc);
int lock_access_fp_lookup(const lock_access_t *acc, uint16_t page, uint32_t *out_user_id);
uint16_t lock_access_fp_count(const lock_access_t *acc);
const lock_access_fp_t *lock_access_fp_at(const lock_access_t *acc, uint16_t index);

/* lock_iface 别名。 */
lock_access_rc_t lock_access_bind_fp(lock_access_t *acc, uint16_t page, uint32_t user_id);
lock_access_rc_t lock_access_unbind_fp(lock_access_t *acc, uint16_t page);
lock_access_rc_t lock_access_user_by_fp(const lock_access_t *acc, uint16_t page, uint32_t *out_user_id);

/* ---- 普通 PIN（单一全局凭据）---- */
lock_access_rc_t lock_access_pin_set(lock_access_t *acc, const uint8_t *digits, uint8_t len,
                                     uint32_t user_id);
/* 普通 PIN 归属改绑/解绑（user_id=0 解绑）：仅改归属不改密码；
 * 未设置 PIN 返回 STATE；当前归属为停用人员时禁止改绑/解绑（CONFLICT）；
 * 目标人员不存在 NOTFOUND、停用 CONFLICT。 */
lock_access_rc_t lock_access_pin_bind(lock_access_t *acc, uint32_t user_id);
uint32_t lock_access_pin_bound_user(const lock_access_t *acc);
int      lock_access_pin_is_set(const lock_access_t *acc);
int lock_access_pin_verify(const lock_access_t *acc, const uint8_t *digits, uint8_t len,
                           uint32_t *out_user_id);
int lock_access_pin_authorize(const lock_access_t *acc, const uint8_t *digits, uint8_t len);

/* ---- 管理员口令摘要（叠加于本地配对配置：已持久化摘要优先，缺失回退编译期默认）---- */

/* 读出已持久化的管理员摘要。未持久化（admin_set=0）时 *is_set=0 且不修改输出缓冲。
 * 长度以固定 LOCK_ACCESS_ADMIN_SALT_LEN/HASH_LEN 返回，便于板端 net_auth 直接校验。 */
lock_access_rc_t lock_access_admin_cred_get(const lock_access_t *acc,
    uint8_t salt[LOCK_ACCESS_ADMIN_SALT_LEN], uint8_t *salt_len,
    uint8_t hash[LOCK_ACCESS_ADMIN_HASH_LEN], uint8_t *hash_len,
    uint32_t *iterations, int *is_set);

/* 写入管理员摘要（需已登录管理）。仅改内存，落盘由调用方 lock_access_flush 完成；
 * 校验 salt_len==16、hash_len==32、iterations 在 (0, 1000000]，否则 ERR_ARG。 */
lock_access_rc_t lock_access_admin_cred_set(lock_access_t *acc,
    const uint8_t *salt, uint8_t salt_len,
    const uint8_t *hash, uint8_t hash_len, uint32_t iterations);

/* ---- 临时码策略（与 03 对齐，完整快照持久化）---- */

/* 全量保存 03 导出的完整策略快照（含 ref/截止/上限/余量/校验值/防窥开关），原子落盘。
 * 会先校验快照再整体替换；落盘失败回滚，返回 ERR_STORE。需已登录（管理增改）。 */
lock_access_rc_t lock_access_policy_store(lock_access_t *acc,
                                          const lock_access_policy_snapshot_t *snap);
/* 读出当前持久化策略快照（供 01 调 lock_pin_policy_import 恢复）。 */
lock_access_rc_t lock_access_policy_load(const lock_access_t *acc,
                                         lock_access_policy_snapshot_t *out);

/* 内部消费扣次：不依赖管理员在线（访客本地用码）。校验目标存在且当前余量==expected_left，
 * 更新为 new_left；若 new_left==0 且 max_uses>0（耗尽）则释放该条容量。落盘失败回滚并返回
 * ERR_STORE（不得授权、不得留下已扣状态）。若记录已变化返回 ERR_STATE。 */
lock_access_rc_t lock_access_temp_consume(lock_access_t *acc, const char *ref,
                                          uint8_t expected_left, uint8_t new_left);

/* 管理便捷接口（需已登录）：设置某临时码余量（不存在则按默认 expire/max 新建）。 */
lock_access_rc_t lock_access_temp_left_set(lock_access_t *acc, const char *ref, uint8_t left);
/* 读取某临时码剩余次数：返回 1=找到（*out_left 有效），0=不存在。只读。 */
int lock_access_temp_left_get(const lock_access_t *acc, const char *ref, uint8_t *out_left);

/* 防窥开关（随策略持久化）。 */
int  lock_access_policy_peek(const lock_access_t *acc);
void lock_access_policy_set_peek(lock_access_t *acc, int enabled);

/* ---- 事件游标（与 05 lock_sequence_t uint64 对齐）---- */
lock_access_rc_t lock_access_event_cursor_set(lock_access_t *acc, uint64_t cursor);
uint64_t lock_access_event_cursor(const lock_access_t *acc);

/* ---- 设备事件号高水位（05 lock_event_window export/restore 专用，与接收端游标独立） ----
 * 序列化格式新增一行 `EL <last_id> <evicted_through>`；旧快照无此行默认 0（向后兼容）。
 * 校验：last_id <= 2^53-1 且 evicted_through <= last_id，否则返回 ERR_ARG 且不修改。 */
lock_access_rc_t lock_access_event_high_water_set(lock_access_t *acc, uint64_t last_id,
                                                  uint64_t evicted_through);
void lock_access_event_high_water_get(const lock_access_t *acc, uint64_t *last_id,
                                      uint64_t *evicted_through);

/* ---- 工具：PIN 加盐摘要（演示级轻量摘要，非生产密码学）---- */
void lock_access_pin_digest(const uint8_t salt[LOCK_ACCESS_PIN_SALT_LEN],
                            const uint8_t *digits, uint8_t len,
                            uint8_t out[LOCK_ACCESS_PIN_DIGEST_LEN]);

#endif /* LOCK_ACCESS_H */
