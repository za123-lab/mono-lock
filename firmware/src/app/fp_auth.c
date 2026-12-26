#if defined(LOCK_INTEG)
/*
 * 指纹认证驱动器实现（仅 LOCK_INTEG 整机集成构建）。说明见 fp_auth.h。
 *
 * 状态机（单命令在途、非阻塞）：
 *   IDLE → [冷却结束] → SYS(ReadSysPara 取容量) → GEN(GenImg) → IMG2TZ(Img2Tz 1) →
 *   SEARCH(Search 1,0,cap) → 结论 → IDLE(冷却)。
 *   - GenImg 无手指/取图失败：按 retry 间隔重发同一 GenImg；整轮超过 8 s 放弃回 IDLE。
 *   - 其他步骤超时/格式错：回 IDLE 稍后重试（不报 FAIL，避免把通信问题当凭据失败）。
 *   - 仅 Search 明确 NOT_FOUND/MISMATCH 才报 FP_AUTH_FAIL。
 * 发送为短帧轮询（≤20 字节，57600 下约 3.5 ms），接收靠 USART2 RXNE 中断环形缓冲，逐字节喂
 * fpm10a 流式解析器，不在等应答时阻塞 Input 任务。
 */
#include <stddef.h>
#include "bsp_usart2.h"
#include "fpm10a.h"
#include "fp_auth.h"

#define FP_AUTH_EXPECT_ADDR     0xFFFFFFFFUL
#define FP_AUTH_CMD_TIMEOUT_MS  1000U  /* SYS/IMG2TZ/SEARCH 单次超时 */
#define FP_AUTH_GEN_ATTEMPT_MS  500U   /* GenImg 单次等应答 */
#define FP_AUTH_GEN_RETRY_MS    120U   /* GenImg 重发间隔 */
#define FP_AUTH_OP_TOTAL_MS     8000U  /* 一轮采集总期限（无手指不会无限占位） */
#define FP_AUTH_IDLE_RETRY_MS   500U   /* 通信失败后回 IDLE 的重试间隔 */

typedef enum
{
    FP_ST_IDLE = 0,
    FP_ST_SYS,
    FP_ST_GEN,
    FP_ST_IMG2TZ,
    FP_ST_SEARCH
} fp_st_t;

volatile uint32_t g_fp_auth_starts;
volatile uint32_t g_fp_auth_ok;
volatile uint32_t g_fp_auth_fail;
volatile uint32_t g_fp_auth_retries;
volatile uint32_t g_fp_auth_capacity;

static fpm10a_parser_t s_parser;
static uint8_t  s_step;
static uint8_t  s_awaiting;   /* 1=已发命令等应答 */
static uint8_t  s_pending;    /* 1=已排定下一步待发送 */
static uint16_t s_capacity;
static uint8_t  s_wait_release;
static uint8_t  s_empty_samples;
static uint8_t  s_result;     /* 待返回结论 FP_AUTH_* */
static uint16_t s_page;       /* 本次命中页号（FP_AUTH_OK 时有效，见 fp_auth.h） */
static uint32_t s_deadline;
static uint32_t s_retry_at;
static uint32_t s_sent_at;
static uint32_t s_op_start;   /* 本轮开始时刻（GenImg 总期限用） */
static uint32_t s_gap_until;  /* IDLE 冷却截止 */

static int fa_reached(uint32_t now, uint32_t deadline)
{
    return ((int32_t)(now - deadline)) >= 0 ? 1 : 0;
}

static void fa_enter(uint8_t step, uint32_t now)
{
    s_step = step;
    s_awaiting = 0u;
    s_pending = 1u;
    if (step == (uint8_t)FP_ST_GEN)
    {
        s_deadline = now + FP_AUTH_GEN_ATTEMPT_MS;
        s_retry_at = now;
    }
    else
    {
        s_deadline = now + FP_AUTH_CMD_TIMEOUT_MS;
    }
}

/* 结束本轮并设定结论（result 为 FP_AUTH_OK / FP_AUTH_FAIL）与冷却。
 * page 仅在 FP_AUTH_OK 时记录（FPM10A 库内页号），其余结论填哨兵值。 */
static void fa_finish(uint32_t now, uint8_t result, uint16_t page)
{
    s_step = (uint8_t)FP_ST_IDLE;
    s_awaiting = 0u;
    s_pending = 0u;
    s_result = result;
    s_page = (result == (uint8_t)FP_AUTH_OK) ? page : (uint16_t)FP_AUTH_PAGE_NONE;
    s_wait_release = 1u;
    s_empty_samples = 0u;
    s_gap_until = now + FP_AUTH_GEN_RETRY_MS;
    if (result == (uint8_t)FP_AUTH_OK)
    {
        g_fp_auth_ok++;
    }
    else
    {
        g_fp_auth_fail++;
    }
}

/* 通信失败/超时：回 IDLE 稍后重试，不产生结论。 */
static void fa_abort_retry(uint32_t now)
{
    s_empty_samples = 0u; /* 通信中断不算抬手，也不解除长按保护 */
    s_step = (uint8_t)FP_ST_IDLE;
    s_awaiting = 0u;
    s_pending = 0u;
    s_gap_until = now + FP_AUTH_IDLE_RETRY_MS;
}

static int fa_send(uint8_t *frame, int n, uint32_t now)
{
    if (n <= 0)
    {
        return -1;
    }
    bsp_usart2_flush_rx();
    fpm10a_parser_reset(&s_parser);
    if (bsp_usart2_send(frame, (uint32_t)n) != 0)
    {
        return -1;
    }
    s_sent_at = now;
    s_awaiting = 1u;
    s_pending = 0u;
    return 0;
}

static void fa_try_send(uint32_t now)
{
    uint8_t frame[24];
    int n = -1;

    if ((s_pending == 0u) || (s_awaiting != 0u))
    {
        return;
    }
    if ((s_step == (uint8_t)FP_ST_GEN) && (fa_reached(now, s_retry_at) == 0))
    {
        return;
    }

    switch (s_step)
    {
    case FP_ST_SYS:
        n = fpm10a_cmd_read_sys_para(frame, sizeof(frame));
        break;
    case FP_ST_GEN:
        n = fpm10a_cmd_gen_img(frame, sizeof(frame));
        break;
    case FP_ST_IMG2TZ:
        n = fpm10a_cmd_img2tz(1u, frame, sizeof(frame));
        break;
    case FP_ST_SEARCH:
        n = fpm10a_cmd_search(1u, 0u, s_capacity, frame, sizeof(frame));
        break;
    default:
        n = -1;
        break;
    }

    if (fa_send(frame, n, now) != 0)
    {
        fa_abort_retry(now);
    }
}

static void fa_handle_frame(uint32_t now)
{
    uint8_t ack = 0u;
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);

    if ((content == NULL) || (len < 1u))
    {
        return;
    }
    s_awaiting = 0u;

    ack = content[0];
    if (((s_step == FP_ST_GEN) || (s_step == FP_ST_IMG2TZ)) && (len != 1u))
    {
        fa_abort_retry(now);
        return;
    }

    switch (s_step)
    {
    case FP_ST_SYS:
    {
        fpm10a_sys_para_t para;
        if ((fpm10a_parse_sys_para(content, len, &ack, &para) == (int)FPM10A_OK) &&
            (ack == (uint8_t)FPM10A_ACK_OK) &&
            (para.capacity >= 1u) && (para.capacity <= (uint16_t)FPM10A_PAGE_COUNT_MAX))
        {
            s_capacity = para.capacity;
            g_fp_auth_capacity = (uint32_t)para.capacity;
            fa_enter(FP_ST_GEN, now);
        }
        else
        {
            fa_abort_retry(now);
        }
        break;
    }
    case FP_ST_GEN:
        if (s_wait_release != 0u)
        {
            if (ack == FPM10A_ACK_NO_FINGER)
            {
                if (++s_empty_samples >= 2u)
                {
                    s_wait_release = 0u;
                }
            }
            else
            {
                s_empty_samples = 0u;
            }
        }
        if ((ack == FPM10A_ACK_OK) && (s_wait_release == 0u))
        {
            fa_enter(FP_ST_IMG2TZ, now);
        }
        else if ((ack == FPM10A_ACK_NO_FINGER) || (ack == FPM10A_ACK_IMG_FAIL) ||
                 (ack == FPM10A_ACK_OK))
        {
            g_fp_auth_retries++;
            s_retry_at = now + FP_AUTH_GEN_RETRY_MS;
            s_pending = 1u; /* 同一步稍后重发 GenImg */
        }
        else
        {
            fa_abort_retry(now);
        }
        break;
    case FP_ST_IMG2TZ:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            fa_enter(FP_ST_SEARCH, now);
        }
        else
        {
            fa_abort_retry(now);
        }
        break;
    case FP_ST_SEARCH:
    {
        uint16_t page = 0u;
        uint16_t score = 0u;
        uint8_t a2 = 0u;
        if (fpm10a_parse_search(content, len, &a2, &page, &score) != (int)FPM10A_OK)
        {
            fa_abort_retry(now);
        }
        else if (a2 == (uint8_t)FPM10A_ACK_OK)
        {
            fa_finish(now, (uint8_t)FP_AUTH_OK, page); /* 命中页号向上层传递 */
        }
        else if ((a2 == (uint8_t)FPM10A_ACK_NOT_FOUND) || (a2 == (uint8_t)FPM10A_ACK_MISMATCH))
        {
            fa_finish(now, (uint8_t)FP_AUTH_FAIL, (uint16_t)FP_AUTH_PAGE_NONE);
        }
        else
        {
            fa_abort_retry(now);
        }
        break;
    }
    default:
        fa_abort_retry(now);
        break;
    }
}

static void fa_drain_rx(uint32_t now)
{
    uint8_t tmp[32];
    uint32_t n;
    uint32_t i;
    int accepted = 0;

    while ((n = bsp_usart2_read(tmp, (uint32_t)sizeof(tmp))) > 0u)
    {
        for (i = 0u; i < n; i++)
        {
            fpm10a_feed_t r = fpm10a_parser_feed(&s_parser, tmp[i]);

            if (r == FPM10A_FEED_FRAME)
            {
                if ((s_step == (uint8_t)FP_ST_IDLE) || (s_awaiting == 0u) || (accepted != 0))
                {
                    continue; /* 空闲/迟到帧：丢弃 */
                }
                if ((fpm10a_parser_pid(&s_parser) != (uint8_t)FPM10A_PID_ACK) ||
                    (fpm10a_parser_address(&s_parser) != (uint32_t)FP_AUTH_EXPECT_ADDR))
                {
                    continue; /* 非目标应答：忽略 */
                }
                accepted = 1;
                fa_handle_frame(now);
            }
        }
    }
}

static void fa_check_timeouts(uint32_t now)
{
    if (s_step == (uint8_t)FP_ST_IDLE)
    {
        return;
    }
    if (s_awaiting == 0u)
    {
        return; /* 待发由 fa_try_send 处理 */
    }
    if (s_step == (uint8_t)FP_ST_GEN)
    {
        if ((uint32_t)(now - s_sent_at) >= FP_AUTH_GEN_ATTEMPT_MS)
        {
            s_awaiting = 0u;
            if (fa_reached(now, s_deadline) != 0)
            {
                fa_abort_retry(now); /* 单次采集超时：回 IDLE 重试 */
                return;
            }
            g_fp_auth_retries++;
            s_retry_at = now + FP_AUTH_GEN_RETRY_MS;
            s_pending = 1u;
        }
    }
    else if (fa_reached(now, s_deadline) != 0)
    {
        fa_abort_retry(now);
    }

    /* 整轮采集总期限：避免无人按手指时长期占位。 */
    if ((s_step != (uint8_t)FP_ST_IDLE) && (fa_reached(now, s_op_start + FP_AUTH_OP_TOTAL_MS) != 0))
    {
        g_fp_auth_retries++;
        fa_abort_retry(now);
    }
}

void fp_auth_init(void)
{
    bsp_usart2_init();
    fpm10a_parser_init(&s_parser);
    s_step = (uint8_t)FP_ST_IDLE;
    s_awaiting = 0u;
    s_pending = 0u;
    s_capacity = 0u;
    s_wait_release = 0u;
    s_empty_samples = 0u;
    s_result = (uint8_t)FP_AUTH_NONE;
    s_page = (uint16_t)FP_AUTH_PAGE_NONE;
    s_deadline = 0u;
    s_retry_at = 0u;
    s_sent_at = 0u;
    s_op_start = 0u;
    s_gap_until = 0u;
}

int fp_auth_poll_page(uint32_t now_ms, uint16_t *page_out)
{
    uint8_t result;
    uint16_t page;

    if (page_out != NULL)
    {
        *page_out = (uint16_t)FP_AUTH_PAGE_NONE; /* 默认无有效页号 */
    }

    if (s_step == (uint8_t)FP_ST_IDLE)
    {
        if (fa_reached(now_ms, s_gap_until) == 0)
        {
            /* 冷却中：仍抽干串口丢弃迟到帧，避免污染下一轮。 */
            fa_drain_rx(now_ms);
            return (int)FP_AUTH_NONE;
        }
        /* 开始新一轮：先读容量。 */
        s_op_start = now_ms;
        g_fp_auth_starts++;
        fa_enter(FP_ST_SYS, now_ms);
    }

    fa_drain_rx(now_ms);
    fa_check_timeouts(now_ms);
    fa_try_send(now_ms);

    result = s_result;
    page = s_page;
    s_result = (uint8_t)FP_AUTH_NONE;
    s_page = (uint16_t)FP_AUTH_PAGE_NONE;
    if ((result == (uint8_t)FP_AUTH_OK) && (page_out != NULL))
    {
        *page_out = page;
    }
    return (int)result;
}

int fp_auth_poll(uint32_t now_ms)
{
    return fp_auth_poll_page(now_ms, NULL);
}
#endif /* LOCK_INTEG */
