#if defined(M2_RFID) || defined(LOCK_INTEG)
/*
 * Bus 任务实现（仅 M2_RFID 验证构建）。设计与边界见 bus_spi.h。
 */
#include <string.h>
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "bus_spi.h"
#include "rc522.h"
#include "w25q128.h"
#include "bsp_spi1.h"
#include "bsp_rfid.h"

#define BUS_QUEUE_LEN       ( 8 )
#define BUS_TASK_PRIO       ( 5 )
#define BUS_STACK_WORDS     ( 512 )

volatile uint32_t g_bus_submit_ok;
volatile uint32_t g_bus_submit_fail;
volatile uint32_t g_bus_exec_done;
volatile uint32_t g_bus_flash_ops;
volatile uint32_t g_bus_rfid_ops;
volatile uint32_t g_bus_seq;
volatile int32_t  g_bus_last_rc;
volatile uint32_t g_bus_rc522_ver;
volatile uint32_t g_bus_rc522_txctl;
volatile uint32_t g_bus_rc522_rfcg;
volatile uint32_t g_bus_rc522_mode;

static StaticQueue_t s_queue_struct;
static uint8_t       s_queue_storage[BUS_QUEUE_LEN * sizeof(bus_req_t)];
static QueueHandle_t s_queue;
static StaticTask_t  s_task_tcb;
static StackType_t   s_task_stack[BUS_STACK_WORDS];

/* 单完成槽：Bus 任务写、submit 读（调用方最多 1 项在途）。 */
static volatile int32_t  s_res_rc;
static volatile uint32_t s_res_jedec;
static volatile uint8_t  s_res_uid[10];
static volatile uint8_t  s_res_uid_len;
static volatile uint32_t s_res_seq;

static int s_rfid_ready;
static int s_spi1_ready;              /* SPI1+片选已初始化（不依赖 RC522 初始化成功） */
static volatile int s_bus_busy;       /* Bus 任务正在执行 SPI1 事务 */
static volatile int s_flash_locked;   /* Flash 适配器持有 SPI1 独占权 */

static void bus_rfid_setup(void)
{
    uint8_t ver = 0u;

    if (s_spi1_ready == 0)
    {
        if (bsp_spi1_init() == 0)
        {
            bsp_rfid_init(); /* 配置 RC522 CS/RST（PG7/PG6）为空闲高，Flash 事务前也会拉高 */
            s_spi1_ready = 1;
        }
    }
    if (s_rfid_ready != 0)
    {
        return;
    }
    if (s_spi1_ready == 0)
    {
        return;
    }
    if (rc522_init(bsp_rfid_bus(), bsp_rfid_ctx()) == RC522_OK)
    {
        uint8_t txctl = 0u;
        uint8_t rfcg = 0u;
        uint8_t mode = 0u;
        if (rc522_read_version(bsp_rfid_bus(), bsp_rfid_ctx(), &ver) == RC522_OK)
        {
            g_bus_rc522_ver = (uint32_t)ver;
        }
        else
        {
            g_bus_rc522_ver = (uint32_t)ver; /* 记录下来，便于诊断 */
        }
        (void)rc522_read_reg(bsp_rfid_bus(), bsp_rfid_ctx(), 0x14u, &txctl); /* TxControlReg */
        (void)rc522_read_reg(bsp_rfid_bus(), bsp_rfid_ctx(), 0x26u, &rfcg);  /* RFCfgReg */
        (void)rc522_read_reg(bsp_rfid_bus(), bsp_rfid_ctx(), 0x11u, &mode);  /* ModeReg */
        g_bus_rc522_txctl = (uint32_t)txctl;
        g_bus_rc522_rfcg = (uint32_t)rfcg;
        g_bus_rc522_mode = (uint32_t)mode;
        s_rfid_ready = 1; /* 版本即使失配也可继续寻卡，仅记录 */
    }
}

/* 执行一条请求：保证片选空闲 → 按 op 分发 → 写回输出字段。 */
static void bus_execute(bus_req_t *r)
{
    switch (r->op)
    {
    case BUS_OP_FLASH_JEDEC:
    {
        uint8_t id[3] = { 0u, 0u, 0u };
        int rc = w25q128_read_jedec(bsp_spi1_bus(), bsp_spi1_ctx(), id);
        r->rc = (int32_t)rc;
        r->jedec = ((uint32_t)id[0] << 16) | ((uint32_t)id[1] << 8) | (uint32_t)id[2];
        g_bus_flash_ops++;
        break;
    }
    case BUS_OP_FLASH_READ:
        if ((r->buf != NULL) && (r->len > 0u))
        {
            r->rc = (int32_t)w25q128_read(bsp_spi1_bus(), bsp_spi1_ctx(), r->addr, r->buf, r->len);
        }
        else
        {
            r->rc = (int32_t)BUS_SPI_ERR_ARG;
        }
        g_bus_flash_ops++;
        break;
    case BUS_OP_RFID_READ_UID:
        bus_rfid_setup();
        bsp_rfid_cs_deassert();
        r->rc = (int32_t)rc522_read_uid(bsp_rfid_bus(), bsp_rfid_ctx(), r->uid, &r->uid_len);
        g_bus_rfid_ops++;
        break;
    default:
        r->rc = (int32_t)BUS_SPI_ERR_ARG;
        break;
    }
    g_bus_last_rc = r->rc;
}

static void bus_task(void *arg)
{
    bus_req_t req;

    ( void ) arg;

    bus_rfid_setup(); /* 调度后先做一次外设初始化（含 SPI1/版本） */

    for ( ;; )
    {
        if (xQueueReceive(s_queue, &req, portMAX_DELAY) == pdPASS)
        {
            /* Flash 适配器持锁期间不触碰 SPI1；请求直接失败，不排队等待。 */
            if (s_flash_locked != 0)
            {
                req.rc = (int32_t)BUS_SPI_ERR_STATE;
            }
            else
            {
                s_bus_busy = 1;
                bus_execute(&req);
                s_bus_busy = 0;
            }
            s_res_rc = req.rc;
            s_res_jedec = req.jedec;
            s_res_uid_len = req.uid_len;
            memcpy((void *)s_res_uid, req.uid, sizeof(s_res_uid));
            s_res_seq = req.seq;
            g_bus_exec_done++;
            if (req.caller != NULL)
            {
                ( void ) xTaskNotifyGive(req.caller);
            }
        }
    }
}

int bus_spi_start(void)
{
    s_queue = xQueueCreateStatic(BUS_QUEUE_LEN, sizeof(bus_req_t), s_queue_storage, &s_queue_struct);
    if (xTaskCreateStatic(bus_task, "Bus", BUS_STACK_WORDS, NULL,
                          BUS_TASK_PRIO, s_task_stack, &s_task_tcb) == NULL)
    {
        return -1;
    }
    if (s_queue == NULL)
    {
        return -1;
    }
    s_rfid_ready = 0;
    g_bus_rc522_ver = 0u;
    return 0;
}

int bus_spi_submit(bus_req_t *req, uint32_t timeout_ms)
{
    uint32_t got;

    if (req == NULL)
    {
        return BUS_SPI_ERR_ARG;
    }
    if (s_queue == NULL)
    {
        return BUS_SPI_ERR_STATE;
    }
    req->caller = xTaskGetCurrentTaskHandle();
    req->seq = ++g_bus_seq;
    req->rc = BUS_SPI_ERR_STATE;

    if (xQueueSend(s_queue, req, 0) != pdPASS)
    {
        g_bus_submit_fail++;
        return BUS_SPI_ERR_TIMEOUT; /* 队列满 */
    }

    got = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));
    if (got == 0u)
    {
        g_bus_submit_fail++;
        return BUS_SPI_ERR_TIMEOUT; /* 等待完成超时 */
    }
    /* 拷贝完成槽输出字段（Bus 任务先写槽再通知，单核下顺序可见）。 */
    req->rc = s_res_rc;
    req->jedec = s_res_jedec;
    req->uid_len = s_res_uid_len;
    memcpy(req->uid, (const void *)s_res_uid, sizeof(req->uid));
    g_bus_submit_ok++;
    return BUS_SPI_OK;
}

int bus_spi_flash_lock(void *ctx)
{
    int ok = 0;

    (void)ctx;
    taskENTER_CRITICAL();
    if ((s_flash_locked == 0) && (s_bus_busy == 0) && (s_spi1_ready != 0))
    {
        s_flash_locked = 1;
        ok = 1;
    }
    taskEXIT_CRITICAL();
    if (ok == 0)
    {
        return -1; /* 忙或 SPI1 未就绪：不发起 Flash 事务 */
    }
    bsp_rfid_cs_deassert(); /* Flash 事务前确保 RC522 片选(PG7)为高、不选中 */
    return 0;
}

void bus_spi_flash_unlock(void *ctx)
{
    (void)ctx;
    bsp_rfid_cs_deassert();
    taskENTER_CRITICAL();
    s_flash_locked = 0;
    taskEXIT_CRITICAL();
}
#endif /* M2_RFID */
