#ifndef HALL_SENSOR_H
#define HALL_SENSOR_H

#include <stdint.h>

/*
 * M2 霍尔门磁 DOUT 状态机（纯 C；无 HAL / RTOS / 动态分配，主机可直接测试）。
 *
 * 来源与边界（docs/03 §2、docs/19 §E）：
 *   - 微雪 49E + LM393 模块：DOUT→PB7，AOUT 不接；PB7 仍为「草案待核」，
 *     本模块不引用任何引脚宏，也不配置 GPIO。
 *   - 只把去抖后的数字电平解释为“磁铁靠近/离开”。安装上近端常对应关门，
 *     但读数不判断锁舌位置、不证明已上锁，也绝不能用于放行、续期或确认授权。
 *   - 单根 DOUT 无法区分“断线/悬空”和某个稳定电平（输入上拉时悬空读 1）。
 *     因此本模块不设“断线”故障态，也不把任何状态当作安全状态；断线的实板
 *     表现与是否需要额外检测待实测后在 05 记录，当前不声称断线可检测。
 *
 * 行为：
 *   - init() 后为 UNKNOWN，某个候选态连续 debounce_ms 后才首次进入 NEAR/FAR
 *     并产生一次事件。UNKNOWN 不等于“门关”或“安全”。
 *   - feed() 先把输入归一化（非 0 视为 1），再按 near_level 映射候选态：
 *     候选变化即重新计时；满 debounce_ms 才生效并回报 HALL_EV_NEAR/FAR。
 *     状态已稳定时同态不再重复回报。
 *   - 相邻采样间隔 > debounce_ms（任务停顿/丢样）时丢弃未确认候选，从本次
 *     重新计满窗口；间隔恰等于 debounce_ms 仍视为连续采样。
 *   - 时间由调用方传入，按 uint32 毫秒无符号差值比较，回绕安全。
 *   - 调用约定：任务上下文串行调用；调用方保证 now 单调（目标板内核 tick）。
 */

typedef enum
{
    HALL_STATE_UNKNOWN = 0, /* 上电后尚未完成首次去抖，不代表门关 */
    HALL_STATE_FAR = 1,     /* 稳态：磁铁离开（/= 已上锁） */
    HALL_STATE_NEAR = 2     /* 稳态：磁铁靠近（/= 已上锁） */
} hall_state_t;

typedef enum
{
    HALL_EV_NONE = 0,
    HALL_EV_NEAR = 1,       /* 首次或再次稳定到 NEAR */
    HALL_EV_FAR = 2         /* 首次或再次稳定到 FAR */
} hall_event_t;

typedef struct
{
    uint32_t debounce_ms;       /* 去抖窗口；0 允许（仅测试/明确立即判定） */
    uint32_t candidate_since_ms;/* 当前候选态开始的时间 */
    uint32_t stable_since_ms;   /* 当前已确认态的起始时间 */
    uint32_t last_feed_ms;      /* 上一次 feed 的时间 */
    uint8_t near_level;         /* 归一化后的“靠近”电平：0 或 1 */
    uint8_t raw_level;          /* 最近一次归一化后的原始电平 */
    uint8_t state;              /* hall_state_t */
    uint8_t candidate_state;    /* hall_state_t，候选稳定态 */
    uint8_t candidate_valid;    /* 1=有候选窗口 */
    uint8_t feed_valid;         /* 1=至少 feed 过一次（用于丢样判断） */
} hall_sensor_t;

/* 初始化：状态 UNKNOWN，丢弃任何旧候选；near_level 非 0 归一化为 1。 */
void hall_sensor_init(hall_sensor_t *s, uint8_t near_level, uint32_t debounce_ms,
                      uint32_t now_ms);

/* 喂一次采样，返回本次确认产生的事件（至多一个）。s 为 NULL 返回 NONE。 */
hall_event_t hall_sensor_feed(hall_sensor_t *s, uint8_t raw_level, uint32_t now_ms);

/* 当前已确认态；s 为 NULL 返回 UNKNOWN。 */
hall_state_t hall_sensor_state(const hall_sensor_t *s);

/* 当前已确认态已持续的毫秒数；UNKNOWN 或 s 为 NULL 返回 0。 */
uint32_t hall_sensor_state_age_ms(const hall_sensor_t *s, uint32_t now_ms);

#endif /* HALL_SENSOR_H */
