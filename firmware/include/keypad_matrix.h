/*
 * 4x4 薄膜矩阵键盘物理层（纯 C，无 HAL/RTOS，主机可单测）。
 *
 * 键位按 docs/19 §A / docs/01 §2.4 的常见键帽排布定义（逻辑行列，非排线顺序）：
 *   R1: 1  2  3  A      R2: 4  5  6  B
 *   R3: 7  8  9  C      R4: *  0  #  D
 * 行列对应的 MCU 引脚在 docs/03 中仍为「草案待核」，本模块不配置任何引脚、
 * 不出现引脚宏：输入是 BSP 采样得到的 16 位触点掩码（bit = row*4 + col，
 * 1 表示该交点导通/按下），由调用方每 10 ms 提供一帧。
 *
 * 语义：
 *   - 整帧消抖：同一掩码连续 KEYPAD_DEBOUNCE_FRAMES 帧才生效，变化当帧只重置计数。
 *   - 单键：稳定后产生 PRESS(key)；换键（未经过全松）产生 RELEASE(旧) + PRESS(新)；
 *     归零产生 RELEASE(旧)。
 *   - 多键或鬼键：任意 >=2 交点同时按下（含 2x2 矩形鬼键）一律拒收，产生一次
 *     REJECT（若之前有单键先发 RELEASE），随后锁出直到整帧全释放（mask==0）才恢复；
 *     锁出期间稳定到单键也不产生 PRESS（“多键锁出至全释放”）。
 *   - 事件最多 2 条/帧（换键为 RELEASE+PRESS，多键为 RELEASE+REJECT）。
 */
#ifndef KEYPAD_MATRIX_H
#define KEYPAD_MATRIX_H

#include <stdint.h>

/* 键码：0..9=数字，10..13=A/B/C/D，14=*，15=#；0xFE=无键；0xFF=多键/鬼键（供 key_input 用）。 */
typedef enum
{
    KEYPAD_KEY_0 = 0,
    KEYPAD_KEY_1 = 1,
    KEYPAD_KEY_2 = 2,
    KEYPAD_KEY_3 = 3,
    KEYPAD_KEY_4 = 4,
    KEYPAD_KEY_5 = 5,
    KEYPAD_KEY_6 = 6,
    KEYPAD_KEY_7 = 7,
    KEYPAD_KEY_8 = 8,
    KEYPAD_KEY_9 = 9,
    KEYPAD_KEY_A = 10,
    KEYPAD_KEY_B = 11,
    KEYPAD_KEY_C = 12,
    KEYPAD_KEY_D = 13,
    KEYPAD_KEY_STAR = 14,
    KEYPAD_KEY_HASH = 15,
    KEYPAD_KEY_NONE = 0xFE,
    KEYPAD_KEY_MULTI = 0xFF
} keypad_key_t;

/* 整帧消抖：10 ms 一帧时连续 3 帧（约 30 ms）。 */
#define KEYPAD_DEBOUNCE_FRAMES 3U

typedef enum
{
    KEYPAD_EV_NONE = 0,
    KEYPAD_EV_PRESS,
    KEYPAD_EV_RELEASE,
    KEYPAD_EV_REJECT
} keypad_event_type_t;

typedef struct
{
    keypad_event_type_t type;
    uint8_t key; /* PRESS/RELEASE 为键码；REJECT 无意义（0） */
} keypad_event_t;

#define KEYPAD_EVENT_MAX 2U

typedef struct
{
    uint8_t count;
    keypad_event_t ev[KEYPAD_EVENT_MAX];
} keypad_events_t;

typedef struct
{
    uint16_t stable_mask; /* 当前消抖后的触点掩码 */
    uint16_t cand_mask;   /* 正在消抖的候选掩码 */
    uint8_t cand_count;   /* 候选连续帧数（饱和到 255） */
    uint8_t locked;       /* 1=多键/鬼键锁出，等待全释放 */
    uint8_t active_key;   /* 当前稳定单键键码，或 KEYPAD_KEY_NONE */
} keypad_matrix_t;

void keypad_matrix_init(keypad_matrix_t *m);

/* 逻辑交点 (row,col) -> 键码；越界返回 KEYPAD_KEY_NONE。 */
uint8_t keypad_matrix_lookup(uint8_t row, uint8_t col);

/* 掩码是否含 2x2 全按矩形（鬼键）；仅诊断与测试用，拒收策略对所有 >=2 键一致。 */
int keypad_matrix_is_ghost(uint16_t mask);

/* 喂入一帧 16 位触点掩码，输出本帧事件（无事件时 out->count==0）。
 * m/out 为 NULL 时安全返回（out 非 NULL 时先清零 count）。 */
void keypad_matrix_feed(keypad_matrix_t *m, uint16_t raw_mask, keypad_events_t *out);

/* 当前应交给 key_input_tick 的 held_key：锁出期间为 KEYPAD_KEY_MULTI；
 * 否则为当前稳定单键键码或 KEYPAD_KEY_NONE。 */
uint8_t keypad_matrix_held(const keypad_matrix_t *m);

#endif /* KEYPAD_MATRIX_H */
