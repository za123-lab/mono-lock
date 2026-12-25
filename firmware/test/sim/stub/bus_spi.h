#ifndef SIM_BUS_SPI_H
#define SIM_BUS_SPI_H

/*
 * SIM-1 主机替身：bus_spi.h
 * 真实 Bus 任务串行调度 SPI1 事务（含 Flash/RC522）。主机侧只实现读卡 UID：
 * 依据模拟器注入的“卡在场 + UID”返回 RC522_OK，否则 RC522_ERR_TIMEOUT。
 * 不替换 rfid_card 的在场去抖裁决。
 */
#include <stdint.h>

typedef enum
{
    BUS_OP_NONE = 0,
    BUS_OP_FLASH_JEDEC = 1,
    BUS_OP_FLASH_READ = 2,
    BUS_OP_RFID_READ_UID = 3
} bus_op_t;

typedef enum
{
    BUS_SPI_OK = 0,
    BUS_SPI_ERR_ARG = -1,
    BUS_SPI_ERR_STATE = -2,
    BUS_SPI_ERR_TIMEOUT = -3
} bus_spi_err_t;

typedef struct
{
    bus_op_t op;
    /* 输入 */
    uint32_t addr;
    uint16_t len;
    uint8_t *buf;
    /* 输出 */
    int32_t rc;
    uint32_t jedec;
    uint8_t uid[10];
    uint8_t uid_len;
    uint32_t seq;
    void *caller;
} bus_req_t;

int bus_spi_submit(bus_req_t *req, uint32_t timeout_ms);

#endif /* SIM_BUS_SPI_H */
