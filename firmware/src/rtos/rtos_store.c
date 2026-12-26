#ifdef LOCK_INTEG
/*
 * 01 总集成 · 板端 W25Q128 凭据存储接线（仅 LOCK_INTEG 构建）。
 *
 * 流程：Input 任务 loopn==5（调度器已启动、Bus 任务已初始化 SPI1）调用
 * rtos_store_board_boot() → lock_store_w25q_init() 校验分区/几何 → 绑定帧层 →
 * 在 lock_integ 初始化（loopn==20）之前 lock_integ_set_access_store(&store)。
 *
 * 分区约束（docs/17 §4 第 14 项、docs/32 §10.4）：
 *   - H1 尚未核实 W25Q128 空闲隔离区，RTOS_STORE_PARTITION_CONFIRMED 必须为 0；
 *     此时 init 返回 -2，不发起任何 Flash 读写，store 不注入，管理写操作返回 -5。
 *   - 核实后只改下面三个常量（base 4 KiB 对齐、sector_count 2..3、避开末尾 2 MiB
 *     与 0xFFF000 扇区），无需改 lock_integ / 适配器。
 * SPI1 协调：适配器所有 Flash 事务经 bus_spi_flash_lock/unlock 串行化并拉高 RC522 CS。
 */
#include <string.h>
#include "rtos_admin.h"
#include "lock_integ.h"
#include "lock_store_w25q.h"
#include "bus_spi.h"
#include "bsp_spi1.h"
#include "h1_io.h"

#define RTOS_STORE_BASE_ADDR           0u
#define RTOS_STORE_SECTOR_COUNT        2u
#define RTOS_STORE_PARTITION_CONFIRMED 0u

static lock_store_w25q_t s_board_w25q;
static lock_access_store_t s_board_store;
static int s_board_store_rc = LOCK_STORE_W25Q_ERR_UNCONFIRMED;
static uint8_t s_board_store_injected;

static void store_report_line(int rc, uint8_t injected)
{
    char line[40];
    size_t p = 0u;
    const char *s = "ST rc=";
    char digits[12];
    size_t n = 0u;
    uint32_t u;

    while (*s != '\0')
    {
        if ((p + 1u) < sizeof(line)) { line[p] = *s; }
        p++;
        s++;
    }
    if (rc < 0)
    {
        if ((p + 1u) < sizeof(line)) { line[p] = '-'; }
        p++;
        u = (uint32_t)(-(rc + 1)) + 1u;
    }
    else
    {
        u = (uint32_t)rc;
    }
    if (u == 0u) { digits[n++] = '0'; }
    else { while (u > 0u) { digits[n++] = (char)('0' + (u % 10u)); u /= 10u; } }
    while (n > 0u)
    {
        n--;
        if ((p + 1u) < sizeof(line)) { line[p] = digits[n]; }
        p++;
    }
    s = " inj=";
    while (*s != '\0')
    {
        if ((p + 1u) < sizeof(line)) { line[p] = *s; }
        p++;
        s++;
    }
    if ((p + 1u) < sizeof(line)) { line[p] = (injected != 0u) ? '1' : '0'; }
    p++;
    s = "\r\n";
    while (*s != '\0')
    {
        if ((p + 1u) < sizeof(line)) { line[p] = *s; }
        p++;
        s++;
    }
    if (p >= sizeof(line)) { p = sizeof(line) - 1u; }
    line[p] = '\0';
    (void)bsp_uart1_send_heartbeat((const uint8_t *)line, (uint32_t)p);
}

int rtos_store_board_boot(void)
{
    lock_store_w25q_cfg_t cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.base_addr = RTOS_STORE_BASE_ADDR;
    cfg.sector_count = RTOS_STORE_SECTOR_COUNT;
    cfg.partition_confirmed = RTOS_STORE_PARTITION_CONFIRMED;
    cfg.bus = bsp_spi1_bus();
    cfg.bus_ctx = bsp_spi1_ctx();
    cfg.bus_lock = bus_spi_flash_lock;
    cfg.bus_unlock = bus_spi_flash_unlock;
    cfg.lock_ctx = NULL;

    s_board_store_injected = 0u;
    s_board_store_rc = lock_store_w25q_init(&s_board_w25q, &cfg);
    if (s_board_store_rc == LOCK_STORE_W25Q_OK)
    {
        s_board_store_rc = lock_store_w25q_bind_store(&s_board_w25q, &s_board_store);
        if (s_board_store_rc == LOCK_STORE_W25Q_OK)
        {
            lock_integ_set_access_store(&s_board_store);
            s_board_store_injected = 1u;
        }
    }
    store_report_line(s_board_store_rc, s_board_store_injected);
    return (s_board_store_rc == LOCK_STORE_W25Q_OK) ? 0 : s_board_store_rc;
}

int rtos_store_board_ready(void)
{
    return (s_board_store_injected != 0u) ? 1 : 0;
}

int rtos_store_board_last_rc(void)
{
    return s_board_store_rc;
}

uint8_t rtos_store_partition_confirmed(void)
{
    return (uint8_t)RTOS_STORE_PARTITION_CONFIRMED;
}
#endif /* LOCK_INTEG */
