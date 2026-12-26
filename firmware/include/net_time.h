/*
 * net_time —— 板端可信时间状态（复用 bsp_rtc + 后备域可信标记）。
 *
 * 依据：docs/07 §2（冷启动通过本地可信初始化或有后备电源的可信 RTC 建立证书校时基准；
 *       时钟丢失先本地维护校准再握手；HELLO 时间只用于握手后校时，禁止跳过证书日期检查）、
 *       docs/04 §6.4（HELLO 回包首次对时，此后每小时 TIME）。
 *
 * 语义：
 *   - 首次上电 bsp_rtc 写入的 2026-01-01 基准不是可信时间（见 bsp_rtc.h）；
 *   - 可信标记存于 RTC 后备域 BKP DR1（与 bsp_rtc 的 DR0 初始化标记独立），
 *     掉电（有 VBAT）保持；标记有效且 RTC 在合理范围内才视为可信；
 *   - 标记无效时若提供本地预置校时（NET_CFG_TRUSTED_UNIX，由本地配对工具生成镜像时
 *     写入，不进仓库），则首次上电写入 RTC 并置可信标记（本地可信初始化）；
 *   - 也支持运行期本地维护校准（net_time_calibrate_local）与握手后网关校时
 *     （net_time_sync_gateway，HELLO/TIME）；未可信时 net_time_now 返回 0，
 *     TLS 层必须拒绝握手。
 */
#ifndef NET_TIME_H
#define NET_TIME_H

#include <stdint.h>

/* 可信时间合法范围：2026-01-01T00:00:01Z .. 2099-12-31T23:59:59Z。 */
#define NET_TIME_MIN_TRUSTED_UNIX 1767225601UL
#define NET_TIME_MAX_TRUSTED_UNIX 4102444799UL

/* 后备域 BKP DR1 可信标记值（"NET1"）。 */
#define NET_TIME_MARKER_MAGIC 0x4E455431UL

/* RTC 后端（板端由 net_board_port.c 绑定 bsp_rtc 与 BKP DR1；主机测试用替身）。 */
typedef struct
{
    void *ctx;
    /* 读 RTC UTC 秒；返回 0 成功。 */
    int (*rtc_get)(void *ctx, uint32_t *unix_out);
    /* 写 RTC UTC 秒；返回 0 成功。 */
    int (*rtc_set)(void *ctx, uint32_t unix_sec);
    /* 读后备域可信标记；返回 0 成功。 */
    int (*marker_get)(void *ctx, uint32_t *marker_out);
    /* 写后备域可信标记；返回 0 成功。 */
    int (*marker_set)(void *ctx, uint32_t marker);
} net_time_backend_t;

typedef struct
{
    const net_time_backend_t *be;
    uint8_t  trusted;           /* 1=当前时间可信 */
    uint8_t  first_local_init;  /* 1=本次初始化由本地预置校时建立可信 */
    uint32_t last_unix;         /* 最近一次成功读/写的时间 */
    uint32_t provision_epoch;   /* 本地预置校时（0=未预置） */
    uint32_t local_calib_count; /* 本地维护校准成功次数 */
    uint32_t gateway_sync_count;/* 网关 HELLO/TIME 校时成功次数 */
    uint32_t err_count;         /* RTC/标记读写失败次数 */
} net_time_t;

/*
 * 初始化：读标记与 RTC；标记有效且时间在合法范围 → 可信；
 * 否则若 provisioned_epoch_unix 在合法范围 → 写入 RTC + 置标记（首次本地可信校时）；
 * 否则保持不可信（不写 RTC、不置标记）。
 */
void net_time_init(net_time_t *t, const net_time_backend_t *be,
                   uint32_t provisioned_epoch_unix);

/* 本地维护校准（需本地受控入口调用，例如串口维护命令/配对工具）：写 RTC 并置可信标记。 */
int net_time_calibrate_local(net_time_t *t, uint32_t unix_sec);

/* 握手后网关校时（HELLO unixSec / TIME unixSec）：写 RTC 并置可信标记。 */
int net_time_sync_gateway(net_time_t *t, uint32_t unix_sec);

/* 当前是否可信。 */
uint8_t net_time_is_trusted(const net_time_t *t);

/* 当前可信 UTC 秒；不可信或读失败返回 0（调用方必须按不可信处理）。 */
uint32_t net_time_now(net_time_t *t);

#endif /* NET_TIME_H */
