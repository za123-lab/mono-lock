/*
 * Bus 任务：SPI1 唯一事务调度者（docs/14 §3、docs/17 §157）。
 *
 * 设计：Input/Store 等调用方经 bus_spi_submit() 把请求写入静态队列；Bus 任务（优先级 5，
 *       栈 512 字）串行取出执行，统一管理片选与 SPI 事务；执行完把结果写入单完成槽并通知
 *       调用方任务。调用方同一时刻最多一项在途（submit 阻塞等待完成）。
 * 互斥：SPI1 上只有 Bus 任务发起事务，天然串行；执行 Flash 事务前确保读卡器片选高，
 *       执行读卡事务前 Flash 片选由 w25q128 驱动在上次事务结束时拉高，空闲全高。
 * 边界：单完成槽适用于单一提交方（本轮仅 Input）。正式接入 Store 并发提交时须改为按调用方
 *       独立完成槽（docs/14 §4），此处标注为待扩展。
 * 启用：整个模块仅在 -ExtraDefines M2_RFID 验证构建编译；默认构建为空翻译单元、HEX 不变。
 */
#ifndef BUS_SPI_H
#define BUS_SPI_H

#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"

typedef enum
{
    BUS_OP_NONE = 0,
    BUS_OP_FLASH_JEDEC = 1,    /* 读 Flash JEDEC（out: jedec 0xEF4018） */
    BUS_OP_FLASH_READ = 2,     /* 读 Flash（in: addr,len,buf；out: rc） */
    BUS_OP_RFID_READ_UID = 3   /* 读卡 UID（out: uid[10],uid_len,rc） */
} bus_op_t;

typedef enum
{
    BUS_SPI_OK = 0,
    BUS_SPI_ERR_ARG = -1,
    BUS_SPI_ERR_STATE = -2,    /* 未启动 */
    BUS_SPI_ERR_TIMEOUT = -3   /* 入队满或等待完成超时 */
} bus_spi_err_t;

typedef struct
{
    bus_op_t op;
    /* 输入 */
    uint32_t addr;        /* FLASH_READ 地址 */
    uint16_t len;         /* FLASH_READ 长度 */
    uint8_t *buf;         /* FLASH_READ 目标缓冲（调用方提供，submit 阻塞期间有效） */
    /* 输出（由 Bus 任务填） */
    int32_t rc;           /* 事务结果：0 成功；负为 rc522/w25q128 错误码 */
    uint32_t jedec;       /* FLASH_JEDEC 值 */
    uint8_t uid[10];      /* RFID UID */
    uint8_t uid_len;      /* RFID UID 长度 */
    uint32_t seq;         /* 请求序号 */
    TaskHandle_t caller;  /* 完成时通知的任务句柄 */
} bus_req_t;

/* 初始化 SPI1 与读卡器 BSP 并创建静态队列/Bus 任务；须在 vTaskStartScheduler 前调用。0=成功。 */
int bus_spi_start(void);

/* 提交并限时等待完成（调用方任务上下文）。0=完成（结果见 *req）；<0 见 bus_spi_err_t。 */
int bus_spi_submit(bus_req_t *req, uint32_t timeout_ms);

/* SPI1 与 Flash 存储适配器协调（W25Q128 适配器注入为 bus_lock/bus_unlock）：
 * 取得 SPI1 事务权（确认 Bus 任务无在途事务、SPI1 已初始化并拉高 RC522 片选 PG7）返回 0；
 * 忙/未就绪返回 -1，调用方不得发起 Flash 事务。成对调用；持锁期间不得再提交 bus_spi_submit。 */
int bus_spi_flash_lock(void *ctx);
void bus_spi_flash_unlock(void *ctx);

/* J-Link / 诊断可观测计数。 */
extern volatile uint32_t g_bus_submit_ok;
extern volatile uint32_t g_bus_submit_fail;
extern volatile uint32_t g_bus_exec_done;
extern volatile uint32_t g_bus_flash_ops;
extern volatile uint32_t g_bus_rfid_ops;
extern volatile uint32_t g_bus_seq;
extern volatile int32_t  g_bus_last_rc;
extern volatile uint32_t g_bus_rc522_ver;   /* 0=未识别；0x91/0x92 为版本 */
extern volatile uint32_t g_bus_rc522_txctl; /* init 后读回 TxControlReg（期望 0x03） */
extern volatile uint32_t g_bus_rc522_rfcg;  /* init 后读回 RFCfgReg（期望 0x7F） */
extern volatile uint32_t g_bus_rc522_mode;  /* init 后读回 ModeReg（期望 0x3D） */

#endif /* BUS_SPI_H */
