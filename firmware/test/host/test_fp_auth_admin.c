/* 指纹管理双采录入回归：模拟传感器 40 ms 延迟应答，验证跨过首次等待窗后的 GenImg
 * 重试仍能正常接收应答并完成录入（adm_send 必须为每次重发刷新本步等待截止）。 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bsp_usart2.h"
#include "fp_auth.h"
#include "fpm10a.h"

static uint8_t tx_buf[96];
static uint32_t tx_len, tx_off, tx_due, now;
static uint8_t gen_ack = FPM10A_ACK_NO_FINGER;
static int stored;
static unsigned gen_count, img2tz_count, regmodel_count, store_count, con_list_count;

void bsp_usart2_init(void) { tx_len = 0; tx_off = 0; }
void bsp_usart2_flush_rx(void) { tx_len = 0; tx_off = 0; }

uint32_t bsp_usart2_read(uint8_t *dst, uint32_t cap)
{
    uint32_t n = 0;
    if ((tx_len > tx_off) && (now >= tx_due))
    {
        n = tx_len - tx_off;
        if (n > cap)
        {
            n = cap; /* 与真实 USART2 环形缓冲一致：按调用方容量分块交付 */
        }
        memcpy(dst, &tx_buf[tx_off], n);
        tx_off += n;
        if (tx_off >= tx_len)
        {
            tx_len = 0;
            tx_off = 0;
        }
    }
    return n;
}

int bsp_usart2_send(const uint8_t *data, uint32_t len)
{
    uint8_t body[40];
    uint16_t size = 1;
    uint32_t latency = 20;
    int n;

    assert(len > 10u && tx_len == 0u);
    memset(body, 0, sizeof(body));
    switch (data[9])
    {
    case FPM10A_CMD_READ_SYS_PARA:
        body[0] = FPM10A_ACK_OK;
        body[5] = 0x01u; /* 容量 300（content[5..6] 大端） */
        body[6] = 0x2Cu;
        size = 17;
        break;
    case FPM10A_CMD_READ_CON_LIST:
    {
        uint8_t index_page = data[10];
        body[0] = FPM10A_ACK_OK;
        size = 33;
        if (index_page == 0u)
        {
            body[1] = (uint8_t)((1u << 0) | (stored ? (1u << 1) : 0u)); /* 页0既有，页1由本次 Store 占用 */
        }
        else
        {
            assert(index_page == 1u);
        }
        con_list_count++;
        break;
    }
    case FPM10A_CMD_GEN_IMG:
        gen_count++;
        body[0] = gen_ack;
        latency = 40; /* 真实传感器应答有延迟，旧缺陷在此延迟下必然丢应答 */
        break;
    case FPM10A_CMD_IMG2TZ:
        img2tz_count++;
        body[0] = FPM10A_ACK_OK;
        break;
    case FPM10A_CMD_REG_MODEL:
        regmodel_count++;
        body[0] = FPM10A_ACK_OK;
        break;
    case FPM10A_CMD_STORE:
        store_count++;
        body[0] = FPM10A_ACK_OK;
        stored = 1;
        break;
    default:
        assert(0);
    }
    n = fpm10a_build_frame(FPM10A_PID_ACK, 0xFFFFFFFFu, body, size, tx_buf, sizeof(tx_buf));
    assert(n > 0);
    tx_len = (uint32_t)n;
    tx_off = 0;
    tx_due = now + latency;
    return 0;
}

static int step(void)
{
    uint16_t page = FP_AUTH_PAGE_NONE;
    int r;
    now += 10u;
    r = fp_auth_admin_enroll_poll(now, &page);
    assert(page == FP_AUTH_PAGE_NONE); /* 非 OK 不给有效页号 */
    return r;
}

int main(void)
{
    int r;
    unsigned i;

    fp_auth_init();
    assert(fp_auth_admin_enroll_begin(NULL, 0u, now, 30000u) == 0);

    /* 1) 先持续"无手指"1.6 s（越过 adm_enter 首次 500 ms 截止），重发必须仍在工作。 */
    for (i = 0; i < 160; i++)
    {
        assert(step() == (int)FP_ADMIN_BUSY);
    }
    assert(fp_auth_admin_stage() == 3u); /* 已进入首次采集阶段并持续重试 */
    assert(gen_count >= 8u);

    /* 2) 此时按上手指：旧代码会因等待窗早已过期而丢掉 OK 应答；修复后应推进到抬指阶段。 */
    gen_ack = FPM10A_ACK_OK;
    for (i = 0; (i < 200) && (fp_auth_admin_stage() != 4u); i++)
    {
        assert(step() == (int)FP_ADMIN_BUSY);
    }
    assert(fp_auth_admin_stage() == 4u);

    /* 3) 抬指：连续两次无手指后进入第二次采集（跨过 WAIT_REL 的等待窗）。 */
    gen_ack = FPM10A_ACK_NO_FINGER;
    for (i = 0; (i < 200) && (fp_auth_admin_stage() != 5u); i++)
    {
        assert(step() == (int)FP_ADMIN_BUSY);
    }
    assert(fp_auth_admin_stage() == 5u);

    /* 4) 第二次按压成功 → Img2Tz/RegModel/Store → 只读回读索引确认页 1 已占用。 */
    gen_ack = FPM10A_ACK_OK;
    r = (int)FP_ADMIN_BUSY;
    for (i = 0; (i < 500) && (r == (int)FP_ADMIN_BUSY); i++)
    {
        uint16_t page = FP_AUTH_PAGE_NONE;
        now += 10u;
        r = fp_auth_admin_enroll_poll(now, &page);
        if (r == (int)FP_ADMIN_OK)
        {
            assert(page == 1u); /* 选中的模块空闲页号正确回传 */
        }
    }
    assert(r == (int)FP_ADMIN_OK);
    assert(img2tz_count == 2u);
    assert(regmodel_count == 1u && store_count == 1u);
    /* 扫描阶段读 2 页（初扫+写后核对），页1由 Store 后索引置位，写后核对通过。 */
    assert(con_list_count == 4u);
    puts("test_fp_auth_admin: PASS");
    return 0;
}
