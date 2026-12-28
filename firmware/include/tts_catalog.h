/*
 * TTS 固定提示目录与 GBK 载荷结构校验（纯 C：无 HAL / RTOS / stdio / snprintf）。
 *
 * 用途（docs/17 计划 20261225-05 P0-1、docs/14 §4 Lock→Audio、docs/19 §D）：
 *   - 只允许“固定提示 ID”。每条目录项保存 GBK 字节、字节长度和建议播报间隔。
 *   - 发送层按 ID 取字节，禁止在运行时拼接 PIN、姓名、卡号等敏感或可变内容
 *     （拼接会被结构校验与审计拒绝，且本目录不含任何此类字段）。
 *   - 首条向量为“大家好”对应 GBK 字节 B4 F3 BC D2 BA C3，用于 T21 样例核对。
 *
 * 载荷校验 tts_catalog_check_payload() 按 GBK 结构逐字节解析：
 *   - 单字节：0x00..0x7F；
 *   - 双字节：前导 0x81..0xFE + 尾字节 0x40..0xFE（0x7F 除外）；
 *   - 空串、超过 420 字节、末尾残缺双字节、非法前导/尾字节都必须被拒，
 *     错误输入绝不允许提交到发送层。
 *
 * 目录维护（如何批量增删改，见 tts_catalog.c 顶部注释）：
 *   1. 在 tts_catalog.c 增加/删除 static const uint8_t 字节数组；
 *   2. 在 s_catalog[] 增/删一行（id、payload、len=sizeof、gap_ms）；
 *   3. 同步 tts_catalog.h 的 tts_id_t 枚举与 TTS_ID_COUNT。
 *   字节数组可用 `python -c "print(list('文案'.encode('gbk')))"` 生成，勿手抄。
 */
#ifndef TTS_CATALOG_H
#define TTS_CATALOG_H

#include <stddef.h>
#include <stdint.h>

/* 单条提示的最大 GBK 载荷字节数（docs/17 计划 20261225-05 P0-1 定为 420）。 */
#define TTS_CATALOG_MAX_PAYLOAD 420U

/* 固定提示 ID。只允许这些值，禁止自由字符串。 */
typedef enum
{
    TTS_ID_NONE = 0,          /* 无效/空 */
    TTS_ID_HELLO = 1,         /* 大家好（首条测试向量 B4 F3 BC D2 BA C3） */
    TTS_ID_ENTER_PASSWORD = 2,/* 请输入密码 */
    TTS_ID_DENIED = 3,        /* 验证失败 */
    TTS_ID_LOCKED = 4,        /* 已锁定 */
    TTS_ID_ENROLL = 5,        /* 请录入指纹 */
    TTS_ID_UNLOCKED = 6,      /* 门已打开 */
    TTS_ID_ERROR = 7,         /* 系统故障 */
    TTS_ID_WELCOME = 8,       /* 欢迎使用 */
    TTS_ID_DOOR_AJAR = 9,     /* 门未关，请关门（门久开主动语音提示） */
    TTS_ID_CARD_WAIT = 10, /* 请贴卡 */
    TTS_ID_FP_REPEAT = 11, /* 请抬手，再按同一手指 */
    TTS_ID_SAVED = 12, /* 录入成功 */
    TTS_ID_FAILED = 13, /* 录入失败，请查看管理端 */
    TTS_ID_CANCEL = 14, /* 录入已取消 */
    TTS_ID_TIMEOUT = 15, /* 录入超时，请重新开始 */
    TTS_ID_COUNT = 16         /* 有效 ID 个数统计（非提示） */
} tts_id_t;

/* 一条固定提示：GBK 字节 + 长度 + 建议播报间隔（毫秒）。 */
typedef struct
{
    uint8_t id;            /* tts_id_t */
    const uint8_t *payload;/* GBK 字节，静态常量，指向只读存储 */
    uint16_t len;          /* 字节数；调用约定保证 <= TTS_CATALOG_MAX_PAYLOAD 且结构合法 */
    uint16_t gap_ms;       /* 建议播报间隔，供 Audio 任务限流用 */
} tts_catalog_entry_t;

/* GBK 载荷结构校验结果。 */
typedef enum
{
    TTS_PAYLOAD_OK = 0,        /* 结构合法，可发送 */
    TTS_PAYLOAD_NULL = 1,      /* p==NULL */
    TTS_PAYLOAD_EMPTY = 2,     /* len==0 */
    TTS_PAYLOAD_TOO_LONG = 3,  /* len > TTS_CATALOG_MAX_PAYLOAD */
    TTS_PAYLOAD_TRUNCATED = 4, /* 末尾仍是 0x81..0xFE 前导字节，缺尾字节 */
    TTS_PAYLOAD_BAD_BYTE = 5   /* 非法前导字节（0x80/0xFF）或非法尾字节 */
} tts_payload_status_t;

/*
 * 按 GBK 结构校验字节载荷。检查顺序：NULL → EMPTY → TOO_LONG → 结构。
 * 返回 TTS_PAYLOAD_OK 才允许提交发送。
 */
tts_payload_status_t tts_catalog_check_payload(const uint8_t *p, uint16_t len);

/* 按 ID 查找目录项；未知 ID（含 0）返回 NULL。 */
const tts_catalog_entry_t *tts_catalog_lookup(uint8_t id);

/* 目录条目数（=表长）。 */
size_t tts_catalog_count(void);

#endif /* TTS_CATALOG_H */
