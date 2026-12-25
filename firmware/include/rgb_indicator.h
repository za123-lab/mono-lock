#ifndef RGB_INDICATOR_H
#define RGB_INDICATOR_H

#include <stdint.h>

/*
 * M2 RGB 状态指示灯逻辑（纯 C；无 HAL / RTOS / 动态分配，主机可直接测试）。
 *
 * 来源与边界（docs/03 §2、docs/19 §F，参考「9组电子锁」RGB 用法）：
 *   - RGB 三色独立 GPIO（R/G/B），共阳、低电平点亮（active-low）；限流须核实，未核不得直驱。
 *   - 状态→颜色：待机/认证中=红、开锁=绿、拒绝=红、录入/管理=蓝+绿(青)。
 *   - 本模块只做“逻辑颜色 + 闪烁门控”，不引用任何引脚；物理电平（active-low）由 bsp_rgb 处理。
 *   - RGB 仅作提示，不参与鉴权；异常时上层退回板载双红灯，本模块 RGB_ST_ERROR 输出 OFF。
 *
 * 颜色以 3 位逻辑掩码表示：bit0=R、bit1=G、bit2=B，1=该色亮。
 */

typedef enum
{
    RGB_COLOR_OFF = 0,
    RGB_COLOR_RED = 1,     /* R */
    RGB_COLOR_GREEN = 2,   /* G */
    RGB_COLOR_BLUE = 4,    /* B */
    RGB_COLOR_YELLOW = 3,  /* R+G */
    RGB_COLOR_CYAN = 6,    /* G+B */
    RGB_COLOR_MAGENTA = 5, /* R+B */
    RGB_COLOR_WHITE = 7    /* R+G+B */
} rgb_color_t;

typedef enum
{
    RGB_ST_IDLE = 0,   /* 待机/锁定 */
    RGB_ST_AUTH,       /* 认证中 */
    RGB_ST_UNLOCKED,   /* 开锁 */
    RGB_ST_DENIED,     /* 拒绝 */
    RGB_ST_ADMIN,      /* 录入/管理 */
    RGB_ST_ERROR       /* 异常 → 退回板载灯，RGB 灭 */
} rgb_state_t;

typedef struct
{
    rgb_state_t state;
    uint8_t blink;       /* 1=闪烁，0=常亮 */
    uint32_t period_ms;  /* 闪烁全周期（前半亮、后半灭） */
    uint32_t last_ms;    /* 周期起点（set/init 时刻） */
    uint8_t phase_on;    /* 1=当前亮相位 */
} rgb_indicator_t;

/* 状态→逻辑颜色（纯函数）。ERROR 返回 OFF。 */
rgb_color_t rgb_state_color(rgb_state_t state);

/* 初始化/重设：状态、是否闪烁、周期、当前时间作为闪烁相位起点。 */
void rgb_indicator_init(rgb_indicator_t *ind, rgb_state_t state, uint8_t blink,
                        uint32_t period_ms, uint32_t now_ms);
void rgb_indicator_set(rgb_indicator_t *ind, rgb_state_t state, uint8_t blink,
                       uint32_t period_ms, uint32_t now_ms);

/* 返回当前应显示的逻辑颜色（含闪烁门控）。blink=0、period=0 或 ERROR 时恒返回状态色。 */
rgb_color_t rgb_indicator_tick(rgb_indicator_t *ind, uint32_t now_ms);

#endif /* RGB_INDICATOR_H */
