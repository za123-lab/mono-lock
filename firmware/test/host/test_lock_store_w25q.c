/*
 * test_lock_store_w25q.c — W25Q128 隔离区存储适配器主机测试（Agent 02 / L2）。
 *
 * 目的（docs/37 02 提示词、docs/32 §6/§8）：
 *   1) 用 WSL gcc 证明：保存后重新初始化能读回人员、密码、卡/指纹授权；
 *   2) 撤销后重载仍拒绝（已撤销凭据不复活，他人不受影响）；
 *   3) 写失败（总线锁失败/擦除失败/半写）不报保存成功，且重载 fail-closed；
 *   4) 未确认分区不读不写、不把未知区域或 AT24C02 当空白；保留区重叠被拒绝；
 *   5) 复用 W25Q 驱动与 SPI1 协调钩子：每次 Flash 事务都在 bus_lock 内、RC522 片选已释放；
 *      首次写入先置标记，写后数据区被擦除也不被当成空白。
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

/* 测试隔离区：1 MiB 处，2 扇区（4 KiB 数据 + 4 KiB 标记）；避开末尾 2 MiB 保留区。 */
#define TEST_BASE   0x00100000u
#define TEST_SECTORS 2u

/* ---- 假 W25Q128 + SPI1 锁模型 ---- */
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

    /* SPI1 协调钩子状态 */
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
    g_fake.rfid_cs_active = 1; /* 初始模拟 RC522 片选未释放，锁钩子必须先释放 */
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

static int fake_lock(void *ctx)
{
    fake_t *f = (fake_t *)ctx;

    if (f->fail_lock != 0) { return -1; }
    if (f->lock_held != 0)
    {
        f->double_lock++;
        return -1;
    }
    f->lock_held = 1;
    f->lock_count++;
    f->rfid_cs_active = 0; /* 01 的锁钩子职责：Flash 事务前释放 RC522 片选 */
    return 0;
}

static void fake_unlock(void *ctx)
{
    fake_t *f = (fake_t *)ctx;

    if (f->lock_held != 0) { f->lock_held = 0; }
    f->unlock_count++;
}

static void fill_cfg(lock_store_w25q_cfg_t *cfg, uint32_t base, uint16_t sectors,
                     uint8_t confirmed)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->base_addr = base;
    cfg->sector_count = sectors;
    cfg->partition_confirmed = confirmed;
    cfg->bus = &g_bus;
    cfg->bus_ctx = &g_fake;
    cfg->bus_lock = fake_lock;
    cfg->bus_unlock = fake_unlock;
    cfg->lock_ctx = &g_fake;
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
/* T1 未确认分区/非法几何：不访问 Flash，不把未知区域当空白            */
/* ================================================================== */
static void test_unconfirmed_and_geometry(void)
{
    lock_store_w25q_cfg_t cfg;
    lock_store_medium_t med;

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

    /* 非法几何：未对齐 / 扇区数不足或过多 / 越界。 */
    fill_cfg(&cfg, TEST_BASE + 1u, TEST_SECTORS, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);
    fill_cfg(&cfg, TEST_BASE, 1u, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);
    fill_cfg(&cfg, TEST_BASE, 4u, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);
    fill_cfg(&cfg, 0x00FFF000u, 2u, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_GEOMETRY);

    /* 覆盖末尾 2 MiB 保留区（含 M1 自检/只读复核的 0xFFF000 扇区）。 */
    fill_cfg(&cfg, 0x00DFF000u, 2u, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_OVERLAP);
    fill_cfg(&cfg, 0x00FFE000u, 2u, 1u);
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_OVERLAP);

    /* 缺总线/锁回调。 */
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 1u);
    cfg.bus = NULL;
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_ARG);
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 1u);
    cfg.bus_lock = NULL;
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_ARG);
    fill_cfg(&cfg, TEST_BASE, TEST_SECTORS, 1u);
    cfg.bus_unlock = NULL;
    CHECK(lock_store_w25q_init(&g_w, &cfg) == LOCK_STORE_W25Q_ERR_ARG);

    CHECK(g_fake.transfer_calls == 0);
    CHECK(g_fake.lock_count == 0);

    /* 合法分区下，介质写超容量在取锁前拒绝，不写隔离区之外。 */
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_store_w25q_medium(&g_w, &med) == LOCK_STORE_W25Q_OK);
    memset(g_snap, 0x11, g_w.capacity + 1u);
    CHECK(med.write(med.ctx, (const uint8_t *)g_snap, g_w.capacity + 1u) < 0);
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

    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK);
    CHECK(g_fake.write_count > 0);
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

    printf("== T4 写失败不报保存成功（锁/擦/半写/读错）==\n");
    fake_reset();
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    lock_access_admin_set_online(&g_acc, 1);
    CHECK(lock_access_user_add(&g_acc, "基线人员", &u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_add(&g_acc, C1, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_OK); /* 提交 S1 */

    /* 4.1 总线锁失败：flush 必须 ERR_STORE，Flash 未改，重载仍是 S1。 */
    g_fake.fail_lock = 1;
    CHECK(lock_access_card_add(&g_acc, C2, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_lock = 0;
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, C1, 4u) == 1);
    CHECK(lock_access_card_authorize(&g_acc, C2, 4u) == 0);

    /* 4.2 擦除失败：flush ERR_STORE；旧数据未被擦，重载仍是 S1。 */
    lock_access_admin_set_online(&g_acc, 1); /* 登录态不落盘，重载后需重新登录 */
    g_fake.fail_erase = 1;
    CHECK(lock_access_user_revoke(&g_acc, u1, &removed, &pin_reset) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_erase = 0;
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_OK);
    CHECK(lock_access_card_authorize(&g_acc, C1, 4u) == 1);

    /* 4.3 半写失败：flush ERR_STORE；重载发现帧损坏 → ERR_STORE（不装演示/不虚报）。 */
    lock_access_admin_set_online(&g_acc, 1); /* 重载后重新登录 */
    g_fake.fail_program_after = g_fake.program_bytes + 20;
    CHECK(lock_access_card_add(&g_acc, C2, 4u, u1) == LOCK_ACCESS_OK);
    CHECK(lock_access_flush(&g_acc) == LOCK_ACCESS_ERR_STORE);
    g_fake.fail_program_after = -1;
    CHECK(env_init(TEST_BASE, TEST_SECTORS, 1u) == LOCK_STORE_W25Q_OK);
    CHECK(lock_access_init(&g_acc, &g_store) == LOCK_ACCESS_ERR_STORE);
    CHECK(lock_access_card_count(&g_acc) == 0u);
    CHECK(lock_access_pin_is_set(&g_acc) == 0);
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

int main(void)
{
    test_unconfirmed_and_geometry();
    test_save_reload();
    test_revoke_reload();
    test_write_failure();
    test_marker_and_first_write_failure();
    printf("test_lock_store_w25q: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
