#ifdef M2_RFID
/*
 * M2 RFID 验证入口实现（仅 M2_RFID 验证构建）。说明见 m2_rfid.h。
 * 整个文件受 M2_RFID 宏保护：默认构建为空翻译单元，不引用 PG6/PG7 或 Bus 任务符号。
 */
#include <stddef.h>
#include <string.h>
#include "h1_io.h"
#include "bus_spi.h"
#include "rc522.h"
#include "rfid_card.h"
#include "rfid_report.h"
#include "m2_rfid.h"

volatile uint32_t g_m2_rfid_init_done;
volatile uint32_t g_m2_rfid_version;
volatile uint32_t g_m2_rfid_present;
volatile uint32_t g_m2_rfid_ev_last;
volatile uint32_t g_m2_rfid_ev_count;
volatile uint32_t g_m2_rfid_reads;
volatile uint32_t g_m2_rfid_no_card;
volatile uint32_t g_m2_rfid_errors;
volatile uint32_t g_m2_rfid_timeouts;
volatile uint32_t g_m2_rfid_rfid_rc;
volatile uint32_t g_m2_rfid_report_count;
volatile uint32_t g_m2_rfid_tx_skip;
volatile uint32_t g_m2_rfid_flash_jedec;
volatile uint32_t g_m2_rfid_flash_ok;
volatile uint32_t g_m2_rfid_flash_bad;

#define M2_RFID_INIT_LOOP        20U    /* 启动约 200 ms 后初始化状态机 */
#define M2_RFID_READ_PERIOD      5U     /* 每 5×10ms=50ms 提交一次读卡 */
#define M2_RFID_FLASH_PERIOD     500U   /* 每 5 s 复核一次 Flash */
#define M2_RFID_DEBOUNCE         2U     /* 默认去抖（随后用 set_debounce 覆盖：有卡1/离卡3） */
#define M2_RFID_SUBMIT_TIMEOUT   150U   /* 单次 Bus 事务等待上限（实际 <50ms） */
#define M2_RFID_FLASH_ADDR       0x00FFF000u /* 末尾扇区（只读复核，不写） */
#define M2_RFID_FLASH_LEN        16u

static rfid_card_t s_card;
static uint8_t     s_flash_base[M2_RFID_FLASH_LEN];
static uint8_t     s_flash_now[M2_RFID_FLASH_LEN];
static uint8_t     s_flash_base_ok;
static char        s_line[RFID_REPORT_LINE_MAX];

static void reply(const char *text)
{
    size_t len = strlen(text);
    if (len > 0U)
    {
        (void)bsp_uart1_send_heartbeat((const uint8_t *)text, (uint32_t)len);
    }
}

static void do_flash_baseline(void)
{
    bus_req_t r;

    memset(&r, 0, sizeof(r));
    r.op = BUS_OP_FLASH_READ;
    r.addr = (uint32_t)M2_RFID_FLASH_ADDR;
    r.len = (uint16_t)M2_RFID_FLASH_LEN;
    r.buf = s_flash_base;
    if ((bus_spi_submit(&r, M2_RFID_SUBMIT_TIMEOUT) == BUS_SPI_OK) && (r.rc == 0))
    {
        s_flash_base_ok = 1u;
    }
}

static void do_flash_check(void)
{
    bus_req_t r;
    int ok = 0;

    /* 读 JEDEC 身份（期望 0x00EF4018）。 */
    memset(&r, 0, sizeof(r));
    r.op = BUS_OP_FLASH_JEDEC;
    if (bus_spi_submit(&r, M2_RFID_SUBMIT_TIMEOUT) == BUS_SPI_OK)
    {
        g_m2_rfid_flash_jedec = r.jedec;
    }

    /* 读末尾扇区样本并与基线逐字节比对。 */
    memset(&r, 0, sizeof(r));
    r.op = BUS_OP_FLASH_READ;
    r.addr = (uint32_t)M2_RFID_FLASH_ADDR;
    r.len = (uint16_t)M2_RFID_FLASH_LEN;
    r.buf = s_flash_now;
    if ((bus_spi_submit(&r, M2_RFID_SUBMIT_TIMEOUT) == BUS_SPI_OK) && (r.rc == 0))
    {
        if (s_flash_base_ok == 0u)
        {
            memcpy(s_flash_base, s_flash_now, M2_RFID_FLASH_LEN);
            s_flash_base_ok = 1u;
            ok = 1;
        }
        else if (memcmp(s_flash_base, s_flash_now, M2_RFID_FLASH_LEN) == 0)
        {
            ok = 1;
        }
    }

    if (ok != 0)
    {
        g_m2_rfid_flash_ok++;
        reply("RF FOK\r\n");
    }
    else
    {
        g_m2_rfid_flash_bad++;
        reply("RF FBAD\r\n");
    }
}

static void send_report(uint8_t ev, uint32_t now_ms)
{
    rfid_report_t rep;
    uint8_t uid[RFID_CARD_UID_MAX];
    size_t len;
    bsp_uart1_tx_result_t rc;

    memset(&rep, 0, sizeof(rep));
    rep.ver = g_m2_rfid_version;
    rep.present = (rfid_card_state(&s_card) == RFID_CARD_PRESENT) ? 1u : 0u;
    if (rep.present != 0u)
    {
        rep.uid_len = rfid_card_uid(&s_card, uid);
        memcpy(rep.uid, uid, rep.uid_len);
    }
    rep.ev = ev;
    rep.age = rfid_card_state_age_ms(&s_card, now_ms);
    rep.n = g_m2_rfid_report_count + 1U;

    len = rfid_report_format(s_line, sizeof(s_line), &rep);
    if ((len > 0U) && (len < sizeof(s_line)))
    {
        rc = bsp_uart1_send_heartbeat((const uint8_t *)s_line, (uint32_t)len);
        if (rc == BSP_UART1_TX_ACCEPTED)
        {
            g_m2_rfid_report_count++;
        }
        else if (rc == BSP_UART1_TX_SKIPPED_BUSY)
        {
            g_m2_rfid_tx_skip++;
        }
        else
        {
            /* 其他失败：丢弃本行，周期行会带最新状态。 */
        }
    }
}

static size_t rd_str(char *b, size_t cap, size_t pos, const char *s)
{
    while (*s != '\0')
    {
        if ((pos + 1u) < cap) { b[pos] = *s; }
        pos++;
        s++;
    }
    return pos;
}

static size_t rd_u32(char *b, size_t cap, size_t pos, uint32_t v)
{
    char d[10];
    size_t n = 0u;
    if (v == 0u) { d[n++] = '0'; }
    else { while (v > 0u) { d[n++] = (char)('0' + (v % 10u)); v /= 10u; } }
    while (n > 0u) { n--; if ((pos + 1u) < cap) { b[pos] = d[n]; } pos++; }
    return pos;
}

/* 初始化诊断行：读回 TxControlReg/RFCfgReg/ModeReg，确认天线是否真的打开。 */
static void send_diag(void)
{
    char b[96];
    size_t pos = 0u;

    pos = rd_str(b, sizeof(b), pos, "RD ver=");
    pos = rd_u32(b, sizeof(b), pos, g_m2_rfid_version);
    pos = rd_str(b, sizeof(b), pos, " tx=");
    pos = rd_u32(b, sizeof(b), pos, g_bus_rc522_txctl);
    pos = rd_str(b, sizeof(b), pos, " rfcg=");
    pos = rd_u32(b, sizeof(b), pos, g_bus_rc522_rfcg);
    pos = rd_str(b, sizeof(b), pos, " mode=");
    pos = rd_u32(b, sizeof(b), pos, g_bus_rc522_mode);
    pos = rd_str(b, sizeof(b), pos, "\r\n");
    if (pos >= sizeof(b)) { pos = sizeof(b) - 1u; }
    b[pos] = '\0';
    (void)bsp_uart1_send_heartbeat((const uint8_t *)b, (uint32_t)pos);
}

/* 原始读卡结果行（调试）：便于观察寻卡/防冲突/UID 的底层成败。 */
static void send_raw(void)
{
    char b[96];
    size_t pos = 0u;
    pos = rd_str(b, sizeof(b), pos, "RSTS rc=");
    pos = rd_u32(b, sizeof(b), pos, (uint32_t)g_m2_rfid_rfid_rc);
    pos = rd_str(b, sizeof(b), pos, " rd=");
    pos = rd_u32(b, sizeof(b), pos, g_m2_rfid_reads);
    pos = rd_str(b, sizeof(b), pos, " nc=");
    pos = rd_u32(b, sizeof(b), pos, g_m2_rfid_no_card);
    pos = rd_str(b, sizeof(b), pos, " er=");
    pos = rd_u32(b, sizeof(b), pos, g_m2_rfid_errors);
    pos = rd_str(b, sizeof(b), pos, "\r\n");
    if (pos >= sizeof(b)) { pos = sizeof(b) - 1u; }
    b[pos] = '\0';
    (void)bsp_uart1_send_heartbeat((const uint8_t *)b, (uint32_t)pos);
}

void m2_rfid_loop(uint32_t loopn, uint32_t now_ms)
{
    if (loopn < M2_RFID_INIT_LOOP)
    {
        return;
    }
    if (loopn == M2_RFID_INIT_LOOP)
    {
        rfid_card_init(&s_card, (uint8_t)M2_RFID_DEBOUNCE, now_ms);
        rfid_card_set_debounce(&s_card, 1u, 3u); /* 有卡 1 次即确认（静止快速识别），离卡 3 次防误离 */
        g_m2_rfid_version = g_bus_rc522_ver; /* Bus 任务优先级更高，调度后已完成初始化 */
        g_m2_rfid_init_done = 1U;
        reply("RFID READY\r\n");
        send_diag();
        do_flash_baseline();
        return;
    }

    if ((loopn % M2_RFID_READ_PERIOD) == 0U)
    {
        bus_req_t req;
        uint8_t present = 0u;
        uint8_t uid[RFID_CARD_UID_MAX];
        uint8_t uid_len = 0u;
        rfid_event_t ev;
        int sub;

        memset(&req, 0, sizeof(req));
        memset(uid, 0, sizeof(uid));
        req.op = BUS_OP_RFID_READ_UID;

        sub = bus_spi_submit(&req, M2_RFID_SUBMIT_TIMEOUT);
        if (sub == BUS_SPI_OK)
        {
            g_m2_rfid_rfid_rc = (uint32_t)req.rc;
            if (req.rc == (int32_t)RC522_OK)
            {
                present = 1u;
                uid_len = req.uid_len;
                memcpy(uid, req.uid, uid_len);
                g_m2_rfid_reads++;
            }
            else if (req.rc == (int32_t)RC522_ERR_TIMEOUT)
            {
                g_m2_rfid_no_card++;
            }
            else
            {
                g_m2_rfid_errors++;
            }
        }
        else
        {
            g_m2_rfid_timeouts++;
        }

        ev = rfid_card_feed(&s_card, present, uid, uid_len, now_ms);
        g_m2_rfid_present = (rfid_card_state(&s_card) == RFID_CARD_PRESENT) ? 1U : 0U;
        if (ev != RFID_EV_NONE)
        {
            g_m2_rfid_ev_count++;
            g_m2_rfid_ev_last = (uint32_t)ev;
        }

        /* 事件立即报；否则每 1 s（loopn%100==50）报一次周期状态。 */
        if ((ev != RFID_EV_NONE) || (((loopn % 100U) == 50U)))
        {
            send_report((uint8_t)ev, now_ms);
        }
        if ((loopn % 100U) == 50U)
        {
            send_raw(); /* 每秒输出一行底层读卡结果，便于诊断 */
        }
    }

    if ((loopn % M2_RFID_FLASH_PERIOD) == 0U)
    {
        do_flash_check();
    }
}
#endif /* M2_RFID */
