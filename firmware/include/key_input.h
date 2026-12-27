/*
 * 按键输入状态机（纯 C，无 HAL/RTOS/动态分配；docs/01 §2.4 键盘规则的逻辑实现）。
 *
 * 输入：每 ~10 ms 调用一次 key_input_tick()，held_key 为 keypad_matrix 当前稳定键
 *       （键码 0..15，无键=KEYPAD_KEY_NONE，多键/鬼键=KEYPAD_KEY_MULTI），now_ms 为
 *       调用方单调毫秒时基（uint32 回绕安全）。
 *
 * 规则（docs/01 §2.4 / 13 T06）：
 *   - 待机/任意模式下输入数字即进入 PIN 模式：若原模式非 PIN，先清空缓冲再追加；
 *     数字保留前导零；缓冲最长 16 位（KEY_INPUT_BUF_MAX），达到 6/12 位不自动提交。
 *     第 17 位起锁存溢出并报 FULL；后续退格不解除溢出，也不得使截断前缀重新有效；
 *     溢出后按 # 整次拒绝并清空（不产生可提交数字），取消/切模式/超时清除溢出状态。
 *   - A/B/C 切换 PIN/指纹/刷卡模式并清空缓冲；D 重播当前非敏感提示，不清缓冲。
 *   - * 短按（按下到松开 < LONG_MS）为退格；长按达到 LONG_MS 立即取消：清空缓冲、
 *     回到 PIN 待机并只报一次 CANCEL；此后松开不再触发退格（长短按互斥）。
 *   - # 提交：缓冲非空时把数字拷入一次性提交槽并清空编辑缓冲，报 SUBMIT，结果 len
 *     为提交位数；缓冲为空时忽略。溢出锁存时整次拒绝（报 SUBMIT、len=0、提交槽为空），
 *     由上层按非法输入失败处理。PIN 数字不出现在本模块任何日志/字符串中。
 *   - 空闲：最后一次按键后 15 s 内无按键且缓冲非空，自动清空并报 TIMEOUT（一次）。
 *   - 多键/鬼键（KEYPAD_KEY_MULTI）：立即终止任何在按/未决的 * 长短按，报一次
 *     REJECT_MULTI；不改动已有缓冲；直到收到全松（NONE）才恢复接收（锁出）。
 *   - 按键直接换键（未出现 NONE 帧）：先按原键已松开处理（* 未触发长按则补一次退格），
 *     再处理新键。
 *
 * 使用约定：任务上下文串行调用；本模块不负责匹配 PIN、失败计数或蜂鸣/LED 反馈。
 */
#ifndef KEY_INPUT_H
#define KEY_INPUT_H

#include <stdint.h>

#include "keypad_matrix.h"

#define KEY_INPUT_BUF_MAX 16U     /* 最长 16 位（docs/01 F16） */
#define KEY_INPUT_IDLE_MS 15000U  /* 输入空闲 15 s 清空 */
#define KEY_INPUT_LONG_MS 800U    /* * 长按判定阈值 */

typedef enum
{
    KI_MODE_PIN = 0,
    KI_MODE_FINGER = 1,
    KI_MODE_CARD = 2
} key_input_mode_t;

typedef enum
{
    KI_EV_NONE = 0,
    KI_EV_APPEND,       /* 追加一位数字（不暴露数字值） */
    KI_EV_FULL,         /* 已满 16 位，数字被忽略 */
    KI_EV_BACKSPACE,    /* * 短按删除最后一位 */
    KI_EV_CANCEL,       /* * 长按取消：清空并回 PIN 待机 */
    KI_EV_SUBMIT,       /* # 提交：已清空编辑缓冲，可用 key_input_take_submit 取 PIN */
    KI_EV_MODE,         /* A/B/C 切换模式，已清空缓冲 */
    KI_EV_REPLAY,       /* D 重播提示 */
    KI_EV_TIMEOUT,      /* 空闲 15 s 清空缓冲 */
    KI_EV_REJECT_MULTI  /* 多键/鬼键拒收（锁出至全松） */
} key_input_event_t;

typedef struct
{
    key_input_event_t event;
    uint8_t mode; /* key_input_mode_t */
    uint8_t len;  /* 事件后编辑缓冲长度；SUBMIT 时为提交位数 */
} key_input_result_t;

typedef struct
{
    uint8_t mode;
    uint8_t len;
    uint8_t digits[KEY_INPUT_BUF_MAX];
    uint8_t submit_len;
    uint8_t submit_digits[KEY_INPUT_BUF_MAX];
    uint8_t prev_key;   /* 上一 tick 的 held_key */
    uint8_t press_active; /* 1=当前键按下跟踪中（* 等待长短判定） */
    uint8_t long_fired; /* 1=本次 * 已触发长按取消 */
    uint8_t multi;      /* 1=多键锁出中，等待全松 */
    uint8_t overflow;   /* 1=已输入第 17 位起锁存溢出，提交整次拒绝；取消/切模式/超时/提交清除 */
    uint32_t press_start_ms;
    uint32_t last_activity_ms;
} key_input_t;

void key_input_init(key_input_t *ki, uint32_t now_ms);

/* 推进一个 tick；返回本 tick 事件，并把事件/模式/长度写入 out（out 可为 NULL）。 */
key_input_event_t key_input_tick(key_input_t *ki, uint8_t held_key, uint32_t now_ms,
                                 key_input_result_t *out);

/* 取走一次性提交槽中的 PIN（调用后槽清零）。返回位数 0..16；cap 不足返回 -1 且仍清零。 */
int key_input_take_submit(key_input_t *ki, uint8_t *out_digits, uint8_t cap);

uint8_t key_input_len(const key_input_t *ki);
uint8_t key_input_mode(const key_input_t *ki);

#endif /* KEY_INPUT_H */
