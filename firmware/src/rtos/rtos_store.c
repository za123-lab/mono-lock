#ifdef LOCK_INTEG
/*
 * 01 总集成 · 板端 W25Q128 凭据存储接线（仅 LOCK_INTEG 构建）。
 *
 * 流程：Input 任务 loopn==5（调度器已启动、Bus 任务已初始化 SPI1）调用
 * rtos_store_board_boot() → lock_store_w25q_init() 校验分区/几何 → 绑定帧层 →
 * 在 lock_integ 初始化（loopn==20）之前 lock_integ_set_access_store(&store)。
 *
 * 02 后续提交 81dccde 契约：适配器经 lock_store_w25q_io_t 的 4 个回调访问 Flash，
 * 每个回调独立经 bus_spi_flash_lock/unlock 取放 SPI1 协调权（Flash CS=PB14，
 * 进入前拉高 RC522 CS=PG7；Bus 任务在持锁期间拒绝 RFID 请求）。适配器不跨回调持锁。
 *
 * 分区参数与依据（02 交付；docs/43 §3.5、docs/17 §4 第 14 项、docs/32 §10）：
 *   - 物理布局：固定 2 个连续、4 KiB 对齐的扇区（8 KiB）：
 *       [0x8B0000, 0x8B0FFF) 数据区（单槽帧：[16B 头 LAS1|seq|len|crc32] + payload）
 *       [0x8B1000, 0x8B1FFF) 已写标记扇区（首次写前编程，之后不擦，防半写误判空白）
 *   - 允许写入区间：base 4 KiB 对齐，且 base >= 0x00100000 且 base + 8 KiB <= 0x00E00000。
 *   - 已知占用/保留区依据：
 *       [0x000000,0x00100000) 前 1 MiB：docs/11 资源账本「事件环初始 1 MiB」预算；
 *       [0x00E00000,0x01000000) 末尾 2 MiB：docs/11「末尾 2 MiB 暂保留」，其中
 *         0x00FFF000 为 M1 自检写测扇区（docs/05 20261224-13 实板擦写并还原全 FF）
 *         且为 m2_rfid 每 5 s 只读 16 B 的地址——该扇区被自检擦写占用，不可作隔离区。
 *   - 本轮实板核实（docs/05 20261227-48，H1/用户书面确认）：
 *       指令 0x03 与 0x0B 两遍全片只读备份（各 16 MiB，SHA-256 同为
 *       00091c7e83b285fb685914a4bc750f50ebd08bb10a27123886d95d103ac994f2）逐字节一致；
 *       占用仅 0x000000/0x008000/0x010000/0x123000/0x556000 与 0xC00000～0xF16FFF，
 *       0x557000～0xBFFFFF 连续 1705 扇区全 FF，历史代码未检出 0x8B0000/0x8B1000 引用。
 *       已获授权在隔离 RC522 后对 0x8B0000/0x8B1000 完成跨页编程、擦除、擦写后断电保持、
 *       相邻 128 KiB 逐字节比对及恢复全 FF（与基线一致）；随后写入历史事件高水位 9 的
 *       初始快照并经冷启动重载核对（docs/46）。
 *   - 注意：若 confirmed=1 而 init 失败，rtos_store_board_boot 注入只读不可用后端，
 *     阻止回退演示凭据（fail-closed）。
 */
#include <string.h>
#include "rtos_admin.h"
#include "lock_integ.h"
#include "lock_event_log.h"
#include "lock_store_w25q.h"
#include "bus_spi.h"
#include "bsp_spi1.h"
#include "w25q128.h"
#include "h1_io.h"

#define RTOS_STORE_BASE_ADDR           0x8B0000u /* 已核实空闲：0x8B0000 数据 / 0x8B1000 标记 */
#define RTOS_STORE_SECTOR_COUNT        LOCK_STORE_W25Q_SECTOR_COUNT
#define RTOS_STORE_PARTITION_CONFIRMED 1u /* 已获书面确认：两遍备份+限定擦写/断电/恢复证据 */

static lock_store_w25q_t s_board_w25q;
static lock_access_store_t s_board_store;
static int s_board_store_rc = LOCK_STORE_W25Q_ERR_UNCONFIRMED;
static uint8_t s_board_store_injected;

/* ---- 已协调 SPI1 访问路径（每个回调独立取/放协调权） ---- */
static int store_io_jedec(void *ctx, uint8_t id[3])
{
    int rc;

    (void)ctx;
    if (bus_spi_flash_lock(NULL) != 0)
    {
        return -1;
    }
    rc = w25q128_read_jedec(bsp_spi1_bus(), bsp_spi1_ctx(), id);
    bus_spi_flash_unlock(NULL);
    return ((rc == W25Q128_OK) || (rc == W25Q128_ERR_JEDEC)) ? 0 : -1;
}

static int store_io_read(void *ctx, uint32_t addr, uint8_t *buf, uint16_t len)
{
    int rc;

    (void)ctx;
    if (bus_spi_flash_lock(NULL) != 0)
    {
        return -1;
    }
    rc = w25q128_read(bsp_spi1_bus(), bsp_spi1_ctx(), addr, buf, len);
    bus_spi_flash_unlock(NULL);
    return (rc == W25Q128_OK) ? 0 : -1;
}

static int store_io_erase(void *ctx, uint32_t addr)
{
    int rc;

    (void)ctx;
    if (bus_spi_flash_lock(NULL) != 0)
    {
        return -1;
    }
    rc = w25q128_erase_sector(bsp_spi1_bus(), bsp_spi1_ctx(), addr);
    bus_spi_flash_unlock(NULL);
    return (rc == W25Q128_OK) ? 0 : -1;
}

static int store_io_program(void *ctx, uint32_t addr, const uint8_t *data, uint16_t len)
{
    int rc;

    (void)ctx;
    if (bus_spi_flash_lock(NULL) != 0)
    {
        return -1;
    }
    rc = w25q128_page_program(bsp_spi1_bus(), bsp_spi1_ctx(), addr, data, len);
    bus_spi_flash_unlock(NULL);
    return (rc == W25Q128_OK) ? 0 : -1;
}

static const lock_store_w25q_io_t s_board_io =
{
    store_io_jedec,
    store_io_read,
    store_io_erase,
    store_io_program,
    NULL
};

static lock_event_log_t s_log;
static int load_events(lock_event_window_t *w)
{
    return lock_event_log_open(&s_log, &s_board_io, w);
}
static int save_event(const lock_event_t *e)
{
    return lock_event_log_append(&s_log, e);
}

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
    cfg.io = &s_board_io;

    s_board_store_injected = 0u;
    s_board_store_rc = lock_store_w25q_init(&s_board_w25q, &cfg);
    if (s_board_store_rc == LOCK_STORE_W25Q_OK)
    {
        s_board_store_rc = lock_store_w25q_bind_store(&s_board_w25q, &s_board_store);
        if (s_board_store_rc == LOCK_STORE_W25Q_OK)
        {
            lock_integ_set_access_store(&s_board_store);
            lock_integ_set_event_log(load_events, save_event);
            s_board_store_injected = 1u;
        }
    }
    /* A configured device must never fall back to demo credentials on probe failure. */
    if ((RTOS_STORE_PARTITION_CONFIRMED != 0u) && (s_board_store_injected == 0u))
    {
        static const lock_access_store_t unavailable = {0};
        lock_integ_set_access_store(&unavailable);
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
