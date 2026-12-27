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
 *       [base, base+4 KiB)   数据区（单槽帧：[16B 头 LAS1|seq|len|crc32] + payload）
 *       [base+4 KiB, base+8 KiB) 已写标记扇区（首次写前编程，之后不擦，防半写误判空白）
 *   - 允许写入区间：base 4 KiB 对齐，且 base >= 0x00100000 且 base + 8 KiB <= 0x00E00000。
 *   - 已知占用/保留区依据：
 *       [0x000000,0x00100000) 前 1 MiB：docs/11 资源账本「事件环初始 1 MiB」预算；
 *       [0x00E00000,0x01000000) 末尾 2 MiB：docs/11「末尾 2 MiB 暂保留」，其中
 *         0x00FFF000 为 M1 自检写测扇区（docs/05 20261224-13 实板擦写并还原全 FF）
 *         且为 m2_rfid 每 5 s 只读 16 B 的地址——该扇区被自检擦写占用，不可作隔离区。
 *   - 已有可靠硬件证据仅证明：器件读 JEDEC 为 EF 40 18、末扇区 0x00FFF000 可擦写并在
 *     整板断电后保持（docs/05 20261224-13）。JEDEC 或全 0xFF 不足以证明
 *     [0x00100000,0x00E00000) 中任一段空闲可写（docs/43 §3.5）。
 *   - 截至本轮 H1 尚未核实空闲隔离区（docs/03 §5「W25Q128 读 ID、隔离区擦写及与 RC522
 *     并发回归」未勾选；docs/05 20261226-37「W25Q 分区均待验证」），故：
 *       RTOS_STORE_PARTITION_CONFIRMED = 0 → init 返回 -2，不发起任何 Flash 事务、不注入
 *       store，管理写操作返回 -5。RTOS_STORE_BASE_ADDR 暂以 0 作「未确认哨兵」：即便误置
 *       confirmed=1，也会因低于允许下界被 init 以 ERR_OVERLAP 拒绝（安全 fail-closed）。
 *   - 待 H1 书面确认后，仅改下面三个常量即可接入（不改 lock_integ / 适配器 / 帧层）：
 *       RTOS_STORE_BASE_ADDR           = 核实后的 4 KiB 对齐空闲扇区起始（>= 0x00100000）
 *       RTOS_STORE_SECTOR_COUNT        = 2（固定：1 数据 + 1 已写标记）
 *       RTOS_STORE_PARTITION_CONFIRMED = 1
 *     待实板确认的具体问题清单见 docs/32 §10.6。
 */
#include <string.h>
#include "rtos_admin.h"
#include "lock_integ.h"
#include "lock_store_w25q.h"
#include "bus_spi.h"
#include "bsp_spi1.h"
#include "w25q128.h"
#include "h1_io.h"

#define RTOS_STORE_BASE_ADDR           0u /* 未确认哨兵：待 H1 核实后填 4 KiB 对齐空闲起始 */
#define RTOS_STORE_SECTOR_COUNT        LOCK_STORE_W25Q_SECTOR_COUNT
#define RTOS_STORE_PARTITION_CONFIRMED 0u /* 未核实保持 0：拒绝访问、不擦写 */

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
