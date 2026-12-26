#if defined(LOCK_INTEG) || defined(NET_HOST_TEST)
/*
 * net_time —— 板端可信时间状态（纯 C，无 HAL/RTOS 依赖，后端注入）。
 */
#include <string.h>
#include "net_time.h"

static int in_range(uint32_t sec)
{
    return (sec >= NET_TIME_MIN_TRUSTED_UNIX) && (sec <= NET_TIME_MAX_TRUSTED_UNIX);
}

static int write_trusted(net_time_t *t, uint32_t unix_sec)
{
    if ((t == NULL) || (t->be == NULL) || (t->be->rtc_set == NULL) ||
        (t->be->marker_set == NULL) || !in_range(unix_sec))
    {
        if (t != NULL)
        {
            t->err_count++;
        }
        return -1;
    }
    if (t->be->rtc_set(t->be->ctx, unix_sec) != 0)
    {
        t->err_count++;
        return -1;
    }
    if (t->be->marker_set(t->be->ctx, NET_TIME_MARKER_MAGIC) != 0)
    {
        t->err_count++;
        t->trusted = 0u;
        return -1;
    }
    t->trusted = 1u;
    t->last_unix = unix_sec;
    return 0;
}

void net_time_init(net_time_t *t, const net_time_backend_t *be,
                   uint32_t provisioned_epoch_unix)
{
    uint32_t marker = 0u;
    uint32_t unix_sec = 0u;

    if (t == NULL)
    {
        return;
    }
    memset(t, 0, sizeof(*t));
    t->be = be;
    t->provision_epoch = provisioned_epoch_unix;

    if ((be == NULL) || (be->rtc_get == NULL) || (be->marker_get == NULL))
    {
        t->err_count++;
        return;
    }

    if ((be->marker_get(be->ctx, &marker) == 0) && (marker == NET_TIME_MARKER_MAGIC) &&
        (be->rtc_get(be->ctx, &unix_sec) == 0) && in_range(unix_sec))
    {
        t->trusted = 1u;
        t->last_unix = unix_sec;
        return;
    }

    /* 后备域标记无效：仅当镜像带本地预置校时（本地受控配对生成）才首次置可信。 */
    if (in_range(provisioned_epoch_unix))
    {
        if (write_trusted(t, provisioned_epoch_unix) == 0)
        {
            t->first_local_init = 1u;
        }
    }
}

int net_time_calibrate_local(net_time_t *t, uint32_t unix_sec)
{
    if (write_trusted(t, unix_sec) != 0)
    {
        return -1;
    }
    t->local_calib_count++;
    return 0;
}

int net_time_sync_gateway(net_time_t *t, uint32_t unix_sec)
{
    if (write_trusted(t, unix_sec) != 0)
    {
        return -1;
    }
    t->gateway_sync_count++;
    return 0;
}

uint8_t net_time_is_trusted(const net_time_t *t)
{
    return ((t != NULL) && (t->trusted != 0u)) ? 1u : 0u;
}

uint32_t net_time_now(net_time_t *t)
{
    uint32_t unix_sec = 0u;

    if ((t == NULL) || (t->trusted == 0u) || (t->be == NULL) || (t->be->rtc_get == NULL))
    {
        return 0u;
    }
    if (t->be->rtc_get(t->be->ctx, &unix_sec) != 0)
    {
        t->err_count++;
        return 0u;
    }
    if (!in_range(unix_sec))
    {
        /* RTC 值异常回退（例如后备域丢失回基准）：撤销可信，禁止用于证书校验。 */
        t->trusted = 0u;
        t->err_count++;
        return 0u;
    }
    t->last_unix = unix_sec;
    return unix_sec;
}

#endif /* LOCK_INTEG || NET_HOST_TEST */
