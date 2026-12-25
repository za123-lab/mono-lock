#ifndef SIM_RC522_H
#define SIM_RC522_H

/*
 * SIM-1 主机替身：rc522.h
 * lock_integ 只用到 RC522_OK 与 RC522_UID_MAX（通过 Bus 结果码判断是否读到卡）。
 * 真实 rc522 驱动核在主机侧不链接。
 */
#include <stdint.h>

#define RC522_UID_MAX 10u

typedef enum
{
    RC522_OK = 0,
    RC522_ERR_ARG = -1,
    RC522_ERR_BUS = -2,
    RC522_ERR_TIMEOUT = -3
} rc522_err_t;

#endif /* SIM_RC522_H */
