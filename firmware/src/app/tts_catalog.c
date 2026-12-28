/*
 * TTS 固定提示目录与 GBK 载荷结构校验实现（纯 C）。语义见 tts_catalog.h。
 *
 * 如何批量增删改提示（与 tts_catalog.h 顶部说明配套）：
 *   1. 生成 GBK 字节：python -c "print(','.join('0x%02X'%b for b in '新文案'.encode('gbk')))"
 *   2. 在本文件下方新增 static const uint8_t s_xxx[] = { ... };
 *   3. 在 s_catalog[] 中按 id 顺序插入 { (uint8_t)TTS_ID_XXX, s_xxx, (uint16_t)sizeof(s_xxx), GAP }；
 *   4. 同步 tts_catalog.h 的 tts_id_t 枚举与 TTS_ID_COUNT。
 *   注意：文案只能固定，禁止拼入 PIN/姓名/卡号；改动后必须重跑 test_tts_catalog。
 */
#include "tts_catalog.h"

/* 每条提示的 GBK 字节（用脚本生成，勿手抄，避免高位字节抄错）。 */
static const uint8_t s_hello[]    = { 0xB4, 0xF3, 0xBC, 0xD2, 0xBA, 0xC3 };                         /* 大家好 */
static const uint8_t s_enter[]    = { 0xC7, 0xEB, 0xCA, 0xE4, 0xC8, 0xEB, 0xC3, 0xDC, 0xC2, 0xEB }; /* 请输入密码 */
static const uint8_t s_denied[]   = { 0xD1, 0xE9, 0xD6, 0xA4, 0xCA, 0xA7, 0xB0, 0xDC };             /* 验证失败 */
static const uint8_t s_locked[]   = { 0xD2, 0xD1, 0xCB, 0xF8, 0xB6, 0xA8 };                         /* 已锁定 */
static const uint8_t s_enroll[]   = { 0xC7, 0xEB, 0xC2, 0xBC, 0xC8, 0xEB, 0xD6, 0xB8, 0xCE, 0xC6 }; /* 请录入指纹 */
static const uint8_t s_unlocked[] = { 0xC3, 0xC5, 0xD2, 0xD1, 0xB4, 0xF2, 0xBF, 0xAA };             /* 门已打开 */
static const uint8_t s_error[]    = { 0xCF, 0xB5, 0xCD, 0xB3, 0xB9, 0xCA, 0xD5, 0xCF };             /* 系统故障 */
static const uint8_t s_welcome[]  = { 0xBB, 0xB6, 0xD3, 0xAD, 0xCA, 0xB9, 0xD3, 0xC3 };             /* 欢迎使用 */
static const uint8_t s_door_ajar[] = { 0xC3, 0xC5, 0xCE, 0xB4, 0xB9, 0xD8, 0xA3, 0xAC, 0xC7, 0xEB, 0xB9, 0xD8, 0xC3, 0xC5 }; /* 门未关，请关门 */

static const uint8_t s_card_wait[] = { 0xC7, 0xEB, 0xCC, 0xF9, 0xBF, 0xA8 }; /* 请贴卡 */
static const uint8_t s_fp_repeat[] = { 0xC7, 0xEB, 0xCC, 0xA7, 0xCA, 0xD6, 0xA3, 0xAC, 0xD4, 0xD9, 0xB0, 0xB4, 0xCD, 0xAC, 0xD2, 0xBB, 0xCA, 0xD6, 0xD6, 0xB8 }; /* 请抬手，再按同一手指 */
static const uint8_t s_saved[] = { 0xC2, 0xBC, 0xC8, 0xEB, 0xB3, 0xC9, 0xB9, 0xA6 }; /* 录入成功 */
static const uint8_t s_failed[] = { 0xC2, 0xBC, 0xC8, 0xEB, 0xCA, 0xA7, 0xB0, 0xDC, 0xA3, 0xAC, 0xC7, 0xEB, 0xB2, 0xE9, 0xBF, 0xB4, 0xB9, 0xDC, 0xC0, 0xED, 0xB6, 0xCB }; /* 录入失败，请查看管理端 */
static const uint8_t s_cancel[] = { 0xC2, 0xBC, 0xC8, 0xEB, 0xD2, 0xD1, 0xC8, 0xA1, 0xCF, 0xFB }; /* 录入已取消 */
static const uint8_t s_timeout[] = { 0xC2, 0xBC, 0xC8, 0xEB, 0xB3, 0xAC, 0xCA, 0xB1, 0xA3, 0xAC, 0xC7, 0xEB, 0xD6, 0xD8, 0xD0, 0xC2, 0xBF, 0xAA, 0xCA, 0xBC }; /* 录入超时，请重新开始 */

/*
 * 固定目录表。gap_ms 为建议播报间隔，供 Audio 任务限流；数值为初始估计，
 * 装实板试听后按 docs/13 T22 校准（当前仅开发侧，未试听）。
 */
static const tts_catalog_entry_t s_catalog[] =
{
    { (uint8_t)TTS_ID_HELLO,          s_hello,    (uint16_t)sizeof(s_hello),    1000U },
    { (uint8_t)TTS_ID_ENTER_PASSWORD, s_enter,    (uint16_t)sizeof(s_enter),    1200U },
    { (uint8_t)TTS_ID_DENIED,         s_denied,   (uint16_t)sizeof(s_denied),   1000U },
    { (uint8_t)TTS_ID_LOCKED,         s_locked,   (uint16_t)sizeof(s_locked),   1500U },
    { (uint8_t)TTS_ID_ENROLL,         s_enroll,   (uint16_t)sizeof(s_enroll),   1500U },
    { (uint8_t)TTS_ID_UNLOCKED,       s_unlocked, (uint16_t)sizeof(s_unlocked), 1200U },
    { (uint8_t)TTS_ID_ERROR,          s_error,    (uint16_t)sizeof(s_error),    1500U },
    { (uint8_t)TTS_ID_WELCOME,        s_welcome,  (uint16_t)sizeof(s_welcome),  1000U },
    { (uint8_t)TTS_ID_DOOR_AJAR,      s_door_ajar,(uint16_t)sizeof(s_door_ajar),1200U },
    { (uint8_t)TTS_ID_CARD_WAIT, s_card_wait, (uint16_t)sizeof(s_card_wait), 1200U },
    { (uint8_t)TTS_ID_FP_REPEAT, s_fp_repeat, (uint16_t)sizeof(s_fp_repeat), 2400U },
    { (uint8_t)TTS_ID_SAVED, s_saved, (uint16_t)sizeof(s_saved), 1200U },
    { (uint8_t)TTS_ID_FAILED, s_failed, (uint16_t)sizeof(s_failed), 2640U },
    { (uint8_t)TTS_ID_CANCEL, s_cancel, (uint16_t)sizeof(s_cancel), 1200U },
    { (uint8_t)TTS_ID_TIMEOUT, s_timeout, (uint16_t)sizeof(s_timeout), 2400U }
};

tts_payload_status_t tts_catalog_check_payload(const uint8_t *p, uint16_t len)
{
    uint16_t i = 0U;

    if (p == NULL)
    {
        return TTS_PAYLOAD_NULL;
    }
    if (len == 0U)
    {
        return TTS_PAYLOAD_EMPTY;
    }
    if (len > (uint16_t)TTS_CATALOG_MAX_PAYLOAD)
    {
        return TTS_PAYLOAD_TOO_LONG;
    }

    while (i < len)
    {
        uint8_t lead = p[i];

        if (lead <= 0x7FU)
        {
            /* ASCII / 单字节区 */
            i++;
        }
        else if ((lead >= 0x81U) && (lead <= 0xFEU))
        {
            uint8_t trail;

            if ((uint16_t)(i + 1U) >= len)
            {
                /* 前导字节后没有尾字节：残缺双字节 */
                return TTS_PAYLOAD_TRUNCATED;
            }
            trail = p[i + 1U];
            if ((trail >= 0x40U) && (trail <= 0xFEU) && (trail != 0x7FU))
            {
                i = (uint16_t)(i + 2U);
            }
            else
            {
                /* 非法尾字节（0x00..0x3F、0x7F、0xFF） */
                return TTS_PAYLOAD_BAD_BYTE;
            }
        }
        else
        {
            /* 0x80 或 0xFF：非法前导字节 */
            return TTS_PAYLOAD_BAD_BYTE;
        }
    }

    return TTS_PAYLOAD_OK;
}

const tts_catalog_entry_t *tts_catalog_lookup(uint8_t id)
{
    size_t i;

    for (i = 0U; i < (sizeof(s_catalog) / sizeof(s_catalog[0])); i++)
    {
        if (s_catalog[i].id == id)
        {
            return &s_catalog[i];
        }
    }
    return NULL;
}

size_t tts_catalog_count(void)
{
    return sizeof(s_catalog) / sizeof(s_catalog[0]);
}
