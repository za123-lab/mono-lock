/*
 * test_lock_store_w25q.c — W25Q128 隔离区存储适配器主机测试（Agent 02 / L2）。
 *
 * 目的（docs/17 §3 02 提示词、docs/32 §6/§8）：
 *   1) 用 WSL gcc 证明：保存后重新初始化能读回人员、密码、卡/指纹授权；
 *   2) 撤销后重载仍拒绝（已撤销凭据不复活，他人不受影响）；
 *   3) 写失败（协调路径锁失败/擦除失败/半写）不报保存成功；写失败后重载不得回退成
 *      演示默认权限（空白介质上写失败也必须 fail-closed）；
 *   4) 未确认分区不读不写、不把未知区域或 AT24C02 当空白；保留区重叠被拒绝；
 *   5) 所有 Flash 事务经注入的已协调 SPI1 访问路径（io 回调）完成，每次回调取/放协调权，
 *      RC522 片选不选中；首次写入先置标记，写后数据区被擦除也不被当成空白；
 *   6) 帧层位于 firmware/src/app + firmware/include，读写无 8 KiB 局部数组（常数级栈）。
 *
 * 仅主机假 Flash（16 MiB 静态数组）；真实板端写入待 H1/01 确认隔离区后由 01 接线。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "lock_access.h"
#include "lock_store_frame.h"
#include "lock_store_w25q.h"
#include "w25q128.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do { g_checks++; if (!(cond)) { g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

/* 测试隔离区：1 MiB 处（允许区间下界），2 扇区（4 KiB 数据 + 4 KiB 标记）。 */
#define TEST_BASE   0x00100000u
#define TEST_SECTORS LOCK_STORE_W25Q_SECTOR_COUNT

/* ---- 假 W25Q128 + 已协调 SPI1 访问路径模型 ---- */
typedef struct
{
    uint8_t jedec[3];

    int cs_active;
    int cs_low_count;
    int cs_high_count;
    int cs_state_violation;
    int xfer_without_cs;
    int transfer_calls;

    int tx_pos;
    uint8_t cmd;
    uint32_t addr;
    uint8_t write_enabled;
    int write_without_wren;

    /* 已协调 SPI1 路径状态（模拟 01 的 Bus 任务/共享仲裁） */
    int lock_held;
    int lock_count;
    int unlock_count;
    int double_lock;
    int no_lock_transfers;
    int rfid_selected_transfers;
    int rfid_cs_active;

    /* 故障注入 */
    int fail_lock;
    int fail_erase;
    int fail_read;
    int fail_program_after; /* <0 关闭；>=0 在已写 N 个数据字节后返回总线错误 */
    int program_bytes;

    /* 写入范围观测 */
    uint32_t write_min;
    uint32_t write_max;
    int write_count;
    int out_of_partition_writes;
    uint32_t allow_base;
    uint32_t allow_end;
} fake_t;

static uint8_t g_flash[W25Q128_CAPACITY_BYTES];
static fake_t g_fake;

static lock_store_w25q_t g_w;
static lock_access_store_t g_store;
static lock_access_t g_acc;
static char g_snap[LOCK_ACCESS_SNAPSHOT_MAX];

static void fake_reset(void)
{
    memset(&g_fake, 0, sizeof(g_fake));
    g_fake.jedec[0] = 0xEFu;
    g_fake.jedec[1] = 0x40u;
    g_fake.jedec[2] = 0x18u;
    g_fake.fail_program_after = -1;
    g_fake.write_min = 0xFFFFFFFFu;
    g_fake.rfid_cs_active = 1; /* 初始模拟 RC522 片选未释放，协调路径必须先释放 */
    memset(g_flash, 0xFF, sizeof(g_flash));
}

static void note_write(uint32_t addr, uint32_t len)
{
    if ((addr < g_fake.allow_base) ||
        ((addr + len) > g_fake.allow_end))
    {
        g_fake.out_of_partition_writes++;
    }
    if (addr < g_fake.write_min) { g_fake.write_min = addr; }
    if ((addr + len) > g_fake.write_max) { g_fake.write_max = addr + len; }
    g_fake.write_count++;
}

static void fake_cs(void *ctx, int active)
{
    fake_t *f = (fake_t *)ctx;

    if (active != 0)
    {
        if (f->cs_active != 0) { f->cs_state_violation++; }
        f->cs_active = 1;
        f->cs_low_count++;
        f->tx_pos = 0;
        f->cmd = 0u;
    }
    else
    {
        if (f->cs_active == 0) { f->cs_state_violation++; }
        f->cs_active = 0;
        f->cs_high_count++;
        f->tx_pos = 0;
    }
}

static int fake_transfer(void *ctx, const uint8_t *tx, uint8_t *rx, uint16_t len)
{
    fake_t *f = (fake_t *)ctx;
    uint16_t i;

    f->transfer_calls++;
    if (f->lock_held == 0) { f->no_lock_transfers++; }
    if (f->rfid_cs_active != 0) { f->rfid_selected_transfers++; }
    if (f->cs_active == 0) { f->xfer_without_cs++; }

    for (i = 0u; i < len; i++)
    {
        int p = f->tx_pos;
        uint8_t out = 0xFFu;

        if (p == 0)
        {
            f->cmd = tx[i];
            f->addr = 0u;
            if (f->cmd == W25Q128_CMD_WRITE_ENABLE) { f->write_enabled = 1u; }
        }
        else if (f->cmd == W25Q128_CMD_JEDEC_ID)
        {
            if ((p >= 1) && (p <= 3)) { out = f->jedec[p - 1]; }
        }
        else if (f->cmd == W25Q128_CMD_READ_STATUS1)
        {
            if (p == 1) { out = 0x00u; } /* WIP=0：擦/写立即完成 */
        }
        else if (f->cmd == W25Q128_CMD_READ_DATA)
        {
            if (f->fail_read != 0) { return W25Q128_ERR_BUS; }
            if (p <= 3)
            {
                f->addr = (f->addr << 8) | (uint32_t)tx[i];
            }
            else
            {
                uint32_t a = f->addr + (uint32_t)(p - 4);
                if (a >= W25Q128_CAPACITY_BYTES) { return W25Q128_ERR_RANGE; }
                out = g_flash[a];
            }
        }
        else if (f->cmd == W25Q128_CMD_PAGE_PROGRAM)
        {
            if (p <= 3)
            {
                f->addr = (f->addr << 8) | (uint32_t)tx[i];
            }
            else
            {
                uint32_t a = f->addr + (uint32_t)(p - 4);
                if (f->write_enabled == 0u) { f->write_without_wren++; }
                if ((f->fail_program_after >= 0) &&
                    (f->program_bytes >= f->fail_program_after))
                {
                    return W25Q128_ERR_BUS; /* 半写：之前的字节已落到假 Flash */
                }
                if (a >= W25Q128_CAPACITY_BYTES) { return W25Q128_ERR_RANGE; }
                g_flash[a] = tx[i];
                f->program_bytes++;
                note_write(a, 1u);
            }
        }
        else if (f->cmd == W25Q128_CMD_SECTOR_ERASE)
        {
            if (p <= 3)
            {
                f->addr = (f->addr << 8) | (uint32_t)tx[i];
                if (p == 3)
                {
                    uint32_t base = f->addr & ~(W25Q128_SECTOR_SIZE - 1u);
                    if (f->write_enabled == 0u) { f->write_without_wren++; }
                    if (f->fail_erase != 0) { return W25Q128_ERR_BUS; }
                    if (base >= W25Q128_CAPACITY_BYTES) { return W25Q128_ERR_RANGE; }
                    note_write(base, W25Q128_SECTOR_SIZE);
                    memset(&g_flash[base], 0xFF, W25Q128_SECTOR_SIZE);
                    f->write_enabled = 0u;
                }
            }
        }

        rx[i] = out;
        f->tx_pos++;
    }
    return 0;
}

static uint32_t fake_millis(void *ctx)
{
    (void)ctx;
    return 0u;
}

static const w25q128_bus_t g_bus =
{
    fake_cs,
    fake_transfer,
    fake_millis
};

/* ---- 已协调 SPI1 访问路径（01 在 Bus 任务/共享仲裁中实现；测试用假锁模拟） ---- */
static int io_begin(void)
{
    if (g_fake.fail_lock != 0) { return -1; }
    if (g_fake.lock_held != 0)
    {
        g_fake.double_lock++;
        return -1;
    }
    g_fake.lock_held = 1;
    g_fake.lock_count++;
    g_fake.rfid_cs_active = 0; /* 协调路径职责：Flash 事务前释放 RC522 片选 */
    return 0;
}

static void io_end(void)
{
    if (g_fake.lock_held != 0) { g_fake.lock_held = 0; }
    g_fake.unlock_count++;
}

static int io_jedec(void *ctx, uint8_t id[3])
{
    int rc;

    (void)ctx;
    if (io_begin() != 0) { return -1; }
    rc = w25q128_read_jedec(&g_bus, &g_fake, id);
    io_end();
    if ((rc == W25Q128_OK) || (rc == W25Q128_ERR_JEDEC)) { return 0; } /* 适配器自行核对 ID */
    return -1;
}

static int io_read(void *ctx, uint32_t addr, uint8_t *buf, uint16_t len)
{
    int rc;

    (void)ctx;
    if (io_begin() != 0) { return -1; }
    rc = w25q128_read(&g_bus, &g_fake, addr, buf, len);
    io_end();
    return (rc == W25Q128_OK) ? 0 : -1;
}

static int io_erase(void *ctx, uint32_t addr)
{
    int rc;

    (void)ctx;
    if (io_begin() != 0) { return -1; }
    rc = w25q128_erase_sector(&g_bus, &g_fake, addr);
    io_end();
    return (rc == W25Q128_OK) ? 0 : -1;
}

static int io_program(void *ctx, uint32_t addr, const uint8_t *data, uint16_t len)
{
    int rc;

    (void)ctx;
    if (io_begin() != 0) { return -1; }
    rc = w25q128_page_program(&g_bus, &g_fake, addr, data, len);
    io_end();
    return (rc == W25Q128_OK) ? 0 : -1;
}

static const lock_store_w25q_io_t g_io =
{
    io_jedec,
    io_read,
    io_erase,
    io_program,
    NULL
};

static void fill_cfg(lock_store_w25q_cfg_t *cfg, uint32_t base, uint16_t sectors,
                     uint8_t confirmed)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->base_addr = base;
    cfg->sector_count = sectors;
    cfg->partition_confirmed = confirmed;
    cfg->io = &g_io;
}

static int env_init(uint32_t base, uint16_t sectors, uint8_t confirmed)
{
    lock_store_w25q_cfg_t cfg;
    int rc;

    fill_cfg(&cfg, base, sectors, confirmed);
    g_fake.allow_base = base;
    g_fake.allow_end = base + (uint32_t)sectors * LOCK_STORE_W25Q_SECTOR_SIZE;
    rc = lock_store_w25q_init(&g_w, &cfg);
    if (rc != LOCK_STORE_W25Q_OK) { return rc; }
    return lock_store_w25q_bind_store(&g_w, &g_store);
}

static void check_bus_clean(void)
{
    CHECK(g_fake.lock_held == 0);
    CHECK(g_fake.lock_count == g_fake.unlock_count);
    CHECK(g_fake.double_lock == 0);
    CHECK(g_fake.no_lock_transfers == 0);
    CHECK(g_fake.rfid_selected_transfers == 0);
    CHECK(g_fake.cs_state_violation == 0);
    CHECK(g_fake.xfer_without_cs == 0);
    CHECK(g_fake.write_without_wren == 0);
    CHECK(g_fake.out_of_partition_writes == 0);
}

static int pin_eq(const uint8_t *digits, uint8_t n, const char *s)
{
    uint8_t i;

    for (i = 0u; i < n; i++)
    {
        if (digits[i] != (uint8_t)(s[i] - '0')) { return 0; }
    }
    return 1;
}

/* ================================================================== */
/* T1 未确认分区/非法几何/保留区：不访问 Flash，不把未知区域当空白     */
/* ================================================================== */
static void test_unconfirmed_and_geometry(void)
{
    lock_store_w25q_cfg_t cfg;
    lock_store_medium_t med;
    lock_store_w25q_io_t bad_io;

    printf("== T1 未确认分区/几何/保留区拒绝，不访问 Flash ==\n");
    fake_reset();
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 0u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_UNCONFIRMED);
    CHECK(g_fake.transfer_calls == 0);
    CHECK(g_fake.lock_count == 0);
    CHECK(g_fake.cs_low_count == 0);

    /* 未确认时 bind/medium 也不可用，且不读未知区域。 */
    CHECK(lock_store_w25q_bind_store(&g_w, &g_store) == LOCK_STORE_W25Q_ERR_ARG);
    CHECK(lock_store_w25q_medium(&g_w, &med) == LOCK_STORE_W25Q_ERR_ARG);
    CHECK(g_fake.transfer_calls == 0);

    /* 非法几何：未对齐 / 扇区数不足、过多 / 越界。 */
    fill_cfg(&cfg, TEST_BASE + 1u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);
    fill_cfg(&cfg, TEST_BASE, 1u, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);
    fill_cfg(&cfg, TEST_BASE, 3u, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);
    fill_cfg(&cfg, TEST_BASE, 4u, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);
    fill_cfg(&cfg, 0x00FFF000u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);

    /* 覆盖末尾 2 MiB 保留区（含 M1 自检 0xFFF000 扇区）。 */
    fill_cfg(&cfg, 0x00DFF000u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_OVERLAP);
    fill_cfg(&cfg, 0x00FFE000u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_OVERLAP);

    /* 覆盖前 1 MiB 事件环预算区。 */
    fill_cfg(&cfg, 0x00000000u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_OVERLAP);
    fill_cfg(&cfg, 0x000FF000u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_OVERLAP);

    /* 缺协调路径/回调。 */
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 1u);
    cfg.io = NULL;
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_ARG);
    bad_io = g_io;
    bad_io.jedec = NULL;
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 1u);
    cfg.io = &bad_io;
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_ARG);
    bad_io = g_io;
    bad_io.read = NULL;
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 1u);
    cfg.io = &bad_io;
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_ARG);
    bad_io = g_io;
    bad_io.erase_sector = NULL;
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 1u);
    cfg.io = &bad_io;
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_ARG);
    bad_io = g_io;
    bad_io.page_program = NULL;
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 1u);
    cfg.io = &bad_io;
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_ARG);

    CHECK(g_fake.transfer_calls == 0);
    CHECK(g_fake.lock_count == 0);

    /* 允许区间上/下边界可用（仅 init，不访问 Flash）。 */
    fill_cfg(&cfg, 0x00100000u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_OK);
    fill_cfg(&cfg, 0x00DFE000u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_OK);
    CHECK(g_fake.transfer_calls == 0);

    /* 合法分区下，介质写超容量在发起任何 Flash 事务前拒绝。 */
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_store_w25q_medium(&g_w, &med) == LOCK_STORE_W25Q_OK);
    memset(g_snap, 0x11, sizeof(g_snap));
    CHECK(med.write(med.ctx, (const uint8_t *)g_snap, LOCK_STORE_FRAME_HEADER,
                    (const uint8_t *)g_snap, g_w.capacity) < 0);
    CHECK(g_fake.transfer_calls == 0);
    CHECK(g_fake.write_count == 0);
    check_bus_clean();
}

/* ================================================================== */
/* T2 空白首启装演示 → 保存 → 重新初始化读回人员/密码/卡/指纹         */
/* ================================================================== */
static void test_save_reload(void)
{
    uint32_t u1 = 0u, u2 = 0u;
    uint32_t len = 0u;
    uint32_t uid = 0u;
    uint8_t newpin[6] = { 0u, 1u, 2u, 3u, 4u, 5u }; /* 含前导零 */
    uint8_t oldpin[6] = { 1u, 2u, 3u, 4u, 5u, 6u };
    const uint8_t C1[4] = { 0x11u, 0x22u, 0x33u, 0x44u };
    const uint8_t C2[4] = { 0x55u, 0x66u, 0x77u, 0x88u };
    char name[32];

    printf("== T2 保存后重新初始化读回人员/密码/卡/指纹 ==\n");
    printf("[w25q] sizeof(frame)=%u sizeof(adapter)=%u\n",
           (unsigned)sizeof(lock_store_frame_t), (unsigned)sizeof(lock_store_w25q_t));
    CHECK(sizeof(lock_store_frame_t) <= 64u);
    CHECK(sizeof(lock_store_w25q_t) <= 128u);

    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK); /* 全 FF → 首次装演示 */
    CHECK(lock_access_card_count(&g_acc) == 4u);
    CHECK(lock_access_pin_is_set(&g_acc) == 1);
    CHECK(g_fake.write_count == 0); /* 只读空白不会写 */
    check_bus_clean();

    CHECK(lock_access_serialize(&g_acc, g_snap, (uint32_t)sizeof(g_snap), &len) == LOCK_ACCESS_OK);
    printf("[w25q] demo snapshot=%u bytes, frame=%u bytes, data capacity=%u bytes\n",
           (unsigned)len, (unsigned)(len + LOCK_STORE_FRAME_HEADER), (unsigned)g_w.capacity);
    CHECK((len + LOCK_STORE_FRAME_HEADER) <= g_w.capacity);

    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "张三", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add(&g_acc, "李四", &u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, C1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, C2, 4u, u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 7u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_pin_set(&g_acc, newpin, 6u, u1) == LOCK_ACCESS_OK);
    lock_access_policy_set_peek(&g_acc, 1);

    CHECK(lock_access_serialize(&g_acc, g_snap, (uint32_t)sizeof(g_snap), &len) == LOCK_ACCESS_OK);
    printf("[w25q] saved snapshot=%u bytes, frame=%u bytes\n",
           (unsigned)len, (unsigned)(len + LOCK_STORE_FRAME_HEADER));
    CHECK((len + LOCK_STORE_FRAME_HEADER) <= g_w.capacity);

    g_fake.lock_count = 0;
    g_fake.unlock_count = 0;
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    CHECK(g_fake.write_count > 0);
    CHECK(g_fake.lock_count >= 2); /* 经已协调路径按事务分次取/放，不整段独占 */
    CHECK(g_fake.write_min >= TEST_BASE);
    CHECK(g_fake.write_max <= (TEST_BASE + TEST_SECTORS * LOCK_STORE_W25Q_SECTOR_SIZE));
    check_bus_clean();

    /* 重新初始化适配器 + lock_access（模拟重启）。 */
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);

    CHECK(lock_access_user_count(&g_acc) == 2u);
    CHECK(lock_access_user_exists(&g_acc, u1) == 1);
    CHECK(lock_access_user_exists(&g_acc, u2) == 1);
    memset(name, 0, sizeof(name));
    CHECK(lock_access_user_name(&g_acc, u1, name, (uint8_t)sizeof(name)) == LOCK_ACCESS_OK);
    CHECK(strcmp(name, "张三") == 0);

    CHECK(lock_access_card_authorize(&g_acc, C1, 4u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, C2, 4u) == 1);
    CHECK(lock_access_card_lookup(&g_acc, C1, 4u, &uid) == 1 && uid == u1);
    CHECK(lock_access_fp_lookup(&g_acc, 7u, &uid) == 1 && uid == u1);

    /* 六位密码含前导零：新码有效、旧演示码失效、归属保留。 */
    CHECK(pin_eq(newpin, 6u, "012345"));
    uid = 0u;
    CHECK(lock_access_pin_verify(&g_acc, newpin, 6u, &uid) == 1 && uid == u1);
    CHECK(lock_access_pin_authorize(&g_acc, oldpin, 6u) == 0);
    CHECK(lock_access_policy_peek(&g_acc) == 1);
    CHECK(lock_access_admin_is_online(&g_acc) == 0); /* 登录态不落盘 */
    check_bus_clean();
}

/* ================================================================== */
/* T3 撤销后重载仍拒绝，他人不受影响                                  */
/* ================================================================== */
static void test_revoke_reload(void)
{
    uint32_t u1 = 0u, u2 = 0u;
    uint16_t removed = 0u;
    int pin_reset = 0;
    uint32_t uid = 0u;
    const uint8_t C1[4] = { 0x21u, 0x22u, 0x23u, 0x24u };
    const uint8_t C2[4] = { 0x31u, 0x32u, 0x33u, 0x34u };

    printf("== T3 撤销后重载仍拒绝 ==\n");
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "撤销对象", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_user_add(&g_acc, "保留对象", &u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, C1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, C2, 4u, u2) == LOCK_ACCESS_OK);
    CHECK(lock_access_fp_add(&g_acc, 9u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);

    CHECK(lock_access_user_revoke(&g_acc, u1, &removed, &pin_reset) == LOCK_ACCESS_OK);
    CHECK(removed == 2u); /* 1 卡 + 1 指纹 */
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);

    /* 重启：撤销的卡/指纹不得复活，保留组仍可用。 */
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, C1, 4u) == 0);
    CHECK(lock_access_fp_lookup(&g_acc, 9u, &uid) == 0);
    CHECK(lock_access_card_authorize(&g_acc, C2, 4u) == 1);
    CHECK(lock_access_user_exists(&g_acc, u2) == 1);
    check_bus_clean();
}

/* ================================================================== */
/* T4 写失败不报保存成功；重载保留旧值或 fail-closed                  */
/* ================================================================== */
static void test_write_failure(void)
{
    uint32_t u1 = 0u;
    uint16_t removed = 0u;
    int pin_reset = 0;
    const uint8_t C1[4] = { 0x41u, 0x42u, 0x43u, 0x44u };
    const uint8_t C2[4] = { 0x51u, 0x52u, 0x53u, 0x54u };

    printf("== T4 写失败不报保存成功（协调锁/擦/半写/读错）==\n");
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "基线人员", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, C1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK); /* 提交 S1 */

    /* 4.1 协调路径取锁失败：flush 必须 ERR_STORE，Flash 未改；同一实例重载仍是 S1。 */
    g_fake.fail_lock = 1;
    CHECK(lock_access_card_add(&g_acc, C2, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_lock = 0;
    CHECK(lock_access_load(&g_acc) == LOCK_ACCESS_OK); /* 旧快照仍在，可回滚 */
    CHECK(lock_access_card_authorize(&g_acc, C1, 4u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, C2, 4u) == 0);

    /* 4.2 擦除失败：flush ERR_STORE；旧数据未被擦，重载仍是 S1。 */
    lock_access_admin_set_online(&g_acc, 1); /* 登录态不落盘，重载后需重新登录 */
    g_fake.fail_erase = 1;
    CHECK(lock_access_user_revoke(&g_acc, u1, &removed, &pin_reset) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_erase = 0;
    CHECK(lock_access_load(&g_acc) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, C1, 4u) == 1);

    /* 4.3 半写失败：flush ERR_STORE；重载发现帧损坏 → ERR_STORE（不装演示/不虚报）。 */
    lock_access_admin_set_online(&g_acc, 1); /* 重载后重新登录 */
    g_fake.fail_program_after = g_fake.program_bytes + 20;
    CHECK(lock_access_card_add(&g_acc, C2, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_program_after = -1;
    CHECK(g_flash[g_w.data_addr] == 0xFFu); /* interrupted body has no committed header */
    CHECK(lock_access_load(&g_acc) == LOCK_ACCESS_ERR_STORE); /* 旧快照已损坏：失败关闭 */
    CHECK(lock_access_card_count(&g_acc) == 0u);
    CHECK(lock_access_pin_is_set(&g_acc) == 0);
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u);
    check_bus_clean();

    /* 4.4 读总线错误不得当空白：init 返回 ERR_STORE，不装演示。 */
    g_fake.fail_read = 1;
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u);
    g_fake.fail_read = 0;

    /* 4.5 JEDEC 不符：读/写都拒绝，不把别的器件当 W25Q128。 */
    g_fake.jedec[0] = 0xC8u;
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u);
    g_fake.jedec[0] = 0xEFu;
    check_bus_clean();
}

/* ================================================================== */
/* T5 标记扇区：写后数据被擦除不当首次；首次半写也不装演示            */
/* ================================================================== */
static void test_marker_and_first_write_failure(void)
{
    uint32_t u1 = 0u;
    const uint8_t C1[4] = { 0x61u, 0x62u, 0x63u, 0x64u };

    printf("== T5 已写标记防止损坏被当成空白 + 首次半写 fail-closed ==\n");
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "标记测试", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, C1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);

    /* 模拟数据扇区被外部擦空但标记仍在：不得判空白/装演示。 */
    memset(&g_flash[TEST_BASE], 0xFF, LOCK_STORE_W25Q_SECTOR_SIZE);
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u);
    CHECK(lock_access_pin_is_set(&g_acc) == 0);
    check_bus_clean();

    /* 首次写入半写（标记 8 B + 20 B 数据后失败）：重载不得当首次装演示。 */
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "首次半写", &u1) == LOCK_ACCESS_OK);
    g_fake.fail_program_after = 8 + 20;
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_program_after = -1;
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u);
    CHECK(lock_access_pin_is_set(&g_acc) == 0);
    check_bus_clean();
}

/* ================================================================== */
/* T6 保存失败/重载语义：空白介质写失败不得回退成演示默认权限          */
/* ================================================================== */
static void test_save_failure_reload_semantics(void)
{
    uint32_t u1 = 0u;
    int rc;

    printf("== T6 空白介质写失败后重载不得恢复演示默认 ==\n");

    /* 6.1 首次保存前协调路径取锁失败：Flash 仍全 FF，但同实例重载必须 ERR_STORE。 */
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK); /* 空白首启装演示 */
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "空白写失败", &u1) == LOCK_ACCESS_OK);
    g_fake.fail_lock = 1;
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_lock = 0;
    CHECK(g_fake.write_count == 0); /* 未触碰 Flash */
    rc = lock_access_load(&g_acc);
    CHECK(rc == LOCK_ACCESS_ERR_STORE); /* 不是 OK/NOTFOUND，不装演示 */
    CHECK(lock_access_card_count(&g_acc) == 0u);
    CHECK(lock_access_pin_is_set(&g_acc) == 0u);
    check_bus_clean();

    /* 6.2 帧超容量被拒绝（写失败）：重载同样不得把空白介质当首次。 */
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    memset(g_snap, 0x22, sizeof(g_snap));
    CHECK(g_store.write(g_store.ctx, g_snap, LOCK_STORE_MEDIUM_MAX) < 0);
    rc = lock_access_load(&g_acc);
    CHECK(rc == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u);
    CHECK(lock_access_pin_is_set(&g_acc) == 0u);
    check_bus_clean();
}

/* ================================================================== */
/* T7 事件编号（EL 高水位/淘汰 + EC 游标）断电保存（新增持久化字段）   */
/* ================================================================== */
static void test_event_high_water_persist(void)
{
    uint64_t last = 0u;
    uint64_t evict = 0u;
    uint64_t cur = 0u;

    printf("== T7 事件编号（EL 高水位/淘汰 + EC 游标）断电保存 ==\n");
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK); /* 空白→演示 */

    /* 设备事件号高水位（05 export）与接收端已提交游标，均为 uint64，禁止截断。 */
    CHECK(lock_access_event_high_water_set(&g_acc, 1234567890123ULL, 1234000000000ULL) == LOCK_ACCESS_OK);
    CHECK(lock_access_event_cursor_set(&g_acc, 1234567890100ULL) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    check_bus_clean();

    /* 重启：重新初始化适配器 + lock_access，事件号/游标应恢复。 */
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    lock_access_event_high_water_get(&g_acc, &last, &evict);
    cur = lock_access_event_cursor(&g_acc);
    CHECK(last == 1234567890123ULL);
    CHECK(evict == 1234000000000ULL);
    CHECK(cur == 1234567890100ULL);
    check_bus_clean();
}

/* ================================================================== */
/* T8 临时码（TR）+ 防窥断电保存；核销后重启余量不复活、耗尽不恢复     */
/* ================================================================== */
static void test_temp_policy_persist(void)
{
    lock_access_policy_snapshot_t snap;
    lock_access_policy_snapshot_t rd;
    uint8_t left = 0u;
    uint8_t i;

    printf("== T8 临时码(TR)+防窥断电保存；核销后重启不恢复 ==\n");
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);

    memset(&snap, 0, sizeof(snap));
    snap.peek_enabled = 1u;
    snap.count = 1u;
    strcpy(snap.items[0].ref, "t00000000000000a1");
    snap.items[0].pin_len = 6u;
    snap.items[0].expire_sec = 2000000000u;
    snap.items[0].max_uses = 3u;
    snap.items[0].left = 3u;

    for (i = 0u; i < LOCK_ACCESS_VERIFIER_BYTES; i++)
    {
        snap.items[0].verifier[i] = (uint8_t)(0xA0u + i);
    }
    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK); /* 内含 flush，落盘成功 */
    check_bus_clean();

    /* 重启：临时码、余量、防窥均应恢复。 */
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    CHECK(lock_access_policy_peek(&g_acc) == 1);
    memset(&rd, 0, sizeof(rd));
    CHECK(lock_access_policy_load(&g_acc, &rd) == LOCK_ACCESS_OK);
    CHECK(rd.count == 1u);
    CHECK(rd.peek_enabled == 1u);
    CHECK(strcmp(rd.items[0].ref, "t00000000000000a1") == 0);
    CHECK(rd.items[0].max_uses == 3u);
    CHECK(rd.items[0].left == 3u);

    /* 核销 3→2，重启后余量仍为 2（不复活为 3）。 */
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000a1", 3u, 2u) == LOCK_ACCESS_OK);
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    CHECK(lock_access_temp_left_get(&g_acc, "t00000000000000a1", &left) == 1 && left == 2u);

    /* 核销 2→1，重启后余量仍为 1。 */
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000a1", 2u, 1u) == LOCK_ACCESS_OK);
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    CHECK(lock_access_temp_left_get(&g_acc, "t00000000000000a1", &left) == 1 && left == 1u);

    /* 核销至 0（耗尽移除），重启后该 ref 不存在（不复活）。 */
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000a1", 1u, 0u) == LOCK_ACCESS_OK);
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    CHECK(lock_access_temp_left_get(&g_acc, "t00000000000000a1", &left) == 0);
    check_bus_clean();
}

/* ================================================================== */
/* T9 存储层对 LA1/LA2/LA3 载荷字节透明（旧数据兼容 / 新版格式基础）   */
/* ================================================================== */
static void test_payload_format_transparent(void)
{
    /* 三种版本行代表旧快照(LA1)、新版(LA2，含 PL 长度)、未知版本(LA3)。
     * 存储适配器只搬运字节，不解析版本；故 LA2 数据写入/读回不被改写，
     * 未知 LA3 也不会被存储层截断——语义解释由 lock_access(B 组)负责。 */
    static const char *cases[3] =
    {
        "LA1\nNU 5\nEC 0\nEL 0 0\nPK 0\nP 1 0 old-six\n",
        "LA2\nNU 7\nPL 12\nEL 9 8\nP 2 0 long-code\n",
        "LA3\nNU 1\nUNKNOWN 42\n"
    };
    uint32_t i;
    char rb[256];
    uint32_t rl = 0u;

    printf("== T9 存储层对 LA1/LA2/LA3 载荷字节透明 ==\n");
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    for (i = 0u; i < 3u; i++)
    {
        uint32_t len = (uint32_t)strlen(cases[i]);

        CHECK(g_store.write(g_store.ctx, cases[i], len) == 0);
        memset(rb, 0, sizeof(rb));
        rl = 0u;
        CHECK(g_store.read(g_store.ctx, rb, (uint32_t)sizeof(rb), &rl) == 0);
        CHECK(rl == len);
        CHECK(memcmp(rb, cases[i], len) == 0);
        check_bus_clean();
    }
}

/* ================================================================== */
/* T10 事件号/临时码写失败：ERR_STORE 不误报，旧有效配置保留          */
/* ================================================================== */
static void test_event_temp_write_failure(void)
{
    uint64_t last = 0u;
    uint64_t evict = 0u;
    uint8_t left = 0u;
    lock_access_policy_snapshot_t snap;

    printf("== T10 事件号/临时码写失败不误报且旧有效配置保留 ==\n");

    /* 建立含事件号与临时码的基线快照 S1。 */
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    memset(&snap, 0, sizeof(snap));
    snap.count = 1u;
    strcpy(snap.items[0].ref, "t00000000000000b2");
    snap.items[0].pin_len = 6u;
    snap.items[0].expire_sec = 2000000000u;
    snap.items[0].max_uses = 5u;
    snap.items[0].left = 5u;

    CHECK(lock_access_policy_store(&g_acc, &snap) == LOCK_ACCESS_OK);
    CHECK(lock_access_event_high_water_set(&g_acc, 500ULL, 480ULL) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK); /* 基线 S1 落盘 */
    check_bus_clean();

    /* 10.1 事件号更新写失败（协调锁失败）：ERR_STORE；重载仍是 S1 的 500/480，未误报新值。 */
    CHECK(lock_access_event_high_water_set(&g_acc, 600ULL, 580ULL) == LOCK_ACCESS_OK);
    g_fake.fail_lock = 1;
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_lock = 0;
    CHECK(lock_access_load(&g_acc) == LOCK_ACCESS_OK);
    lock_access_event_high_water_get(&g_acc, &last, &evict);
    CHECK(last == 500ULL && evict == 480ULL);

    /* 10.2 临时码核销写失败（擦除失败）：ERR_STORE 不扣次；重载余量仍 5。 */
    lock_access_admin_set_online(&g_acc, 1); /* 重载后内存登录态需重建（不落盘） */
    g_fake.fail_erase = 1;
    CHECK(lock_access_temp_consume(&g_acc, "t00000000000000b2", 5u, 4u) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_erase = 0;
    CHECK(lock_access_load(&g_acc) == LOCK_ACCESS_OK);
    CHECK(lock_access_temp_left_get(&g_acc, "t00000000000000b2", &left) == 1 && left == 5u);
    check_bus_clean();
}

int main(void)
{
    test_unconfirmed_and_geometry();
    test_save_reload();
    test_revoke_reload();
    test_write_failure();
    test_marker_and_first_write_failure();
    test_save_failure_reload_semantics();
    test_event_high_water_persist();
    test_temp_policy_persist();
    test_payload_format_transparent();
    test_event_temp_write_failure();
    printf("test_lock_store_w25q: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
