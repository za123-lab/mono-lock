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

static void adm_reset(void); /* 管理状态复位（定义见文件末尾管理区） */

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
    adm_reset();
}

int fp_auth_poll_page(uint32_t now_ms, uint16_t *page_out)
{
    uint8_t result;
    uint16_t page;

    if (page_out != NULL)
    {
        *page_out = (uint16_t)FP_AUTH_PAGE_NONE; /* 默认无有效页号 */
    }
    if (fp_auth_admin_active() != 0)
    {
        return (int)FP_AUTH_NONE; /* 管理操作占用 USART2 期间不发起认证、不产生认证结论 */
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

/* ================================================================== */
/* 指纹管理（双采录入 / 指定页删除）：与认证共用 USART2 与协议核        */
/* ================================================================== */

#define ADM_OP_ENROLL        0u
#define ADM_OP_DELETE        1u
#define ADM_PURPOSE_ENROLL   0u /* 录入前：找空闲页 */
#define ADM_PURPOSE_STORED   1u /* 录入后：确认目标页已占用 */
#define ADM_PURPOSE_DEL_PRE  2u /* 删除前：确认目标页已占用 */
#define ADM_PURPOSE_DEL_POST 3u /* 删除后：确认目标页已释放 */

#define ADM_CMD_TIMEOUT_MS   1000U
#define ADM_WRITE_TIMEOUT_MS 3000U
#define ADM_GEN_ATTEMPT_MS   500U
#define ADM_GEN_RETRY_MS     120U
#define ADM_DEFAULT_TOTAL_MS 30000U
#define ADM_RESUME_GAP_MS    200U

typedef enum
{
    ADM_ST_IDLE = 0,
    ADM_ST_SYS,
    ADM_ST_IDX,
    ADM_ST_GEN1,
    ADM_ST_IMG2TZ1,
    ADM_ST_WAIT_REL,
    ADM_ST_GEN2,
    ADM_ST_IMG2TZ2,
    ADM_ST_REGMODEL,
    ADM_ST_STORE,
    ADM_ST_VERIFY,
    ADM_ST_DEL,
    ADM_ST_DEL_VERIFY
} adm_st_t;

static uint8_t          s_adm_active;
static uint8_t          s_adm_op;
static uint8_t          s_adm_purpose;
static uint8_t          s_adm_step;
static uint8_t          s_adm_awaiting;
static uint8_t          s_adm_pending;
static uint8_t          s_adm_result;
static uint8_t          s_adm_cancel;
static uint8_t          s_adm_empty_samples;
static uint16_t         s_adm_page;
static uint16_t         s_adm_capacity;
static uint16_t         s_adm_idx_page;
static uint32_t         s_adm_deadline;
static uint32_t         s_adm_retry_at;
static uint32_t         s_adm_op_deadline;
static uint8_t          s_adm_bits[FP_ADMIN_BITS_MAX];
static uint16_t         s_adm_bits_len;
static fpm10a_index_t   s_adm_idx; /* 1004 B 静态，避免放 Input 任务栈 */

static void adm_reset(void)
{
    s_adm_active = 0u;
    s_adm_op = 0u;
    s_adm_purpose = 0u;
    s_adm_step = (uint8_t)ADM_ST_IDLE;
    s_adm_awaiting = 0u;
    s_adm_pending = 0u;
    s_adm_result = (uint8_t)FP_ADMIN_BUSY;
    s_adm_cancel = 0u;
    s_adm_empty_samples = 0u;
    s_adm_page = 0u;
    s_adm_capacity = 0u;
    s_adm_idx_page = 0u;
    s_adm_deadline = 0u;
    s_adm_retry_at = 0u;
    s_adm_op_deadline = 0u;
    s_adm_bits_len = 0u;
    s_adm_idx.covered = 0u;
    s_adm_idx.count = 0u;
}

static int adm_bit_used(uint16_t page)
{
    if ((s_adm_bits_len == 0u) || (page >= (uint16_t)(s_adm_bits_len * 8u)))
    {
        return 0;
    }
    return ((s_adm_bits[page / 8u] >> (page % 8u)) & 1u) != 0u ? 1 : 0;
}

static void adm_finish(uint8_t result)
{
    s_adm_result = result;
    s_adm_awaiting = 0u;
    s_adm_pending = 0u;
    s_adm_step = (uint8_t)ADM_ST_IDLE;
}

static void adm_enter(uint8_t step, uint32_t now)
{
    s_adm_step = step;
    s_adm_awaiting = 0u;
    s_adm_pending = 1u;
    if ((step == (uint8_t)ADM_ST_GEN1) || (step == (uint8_t)ADM_ST_GEN2) ||
        (step == (uint8_t)ADM_ST_WAIT_REL))
    {
        s_adm_deadline = now + ADM_GEN_ATTEMPT_MS;
        s_adm_retry_at = now;
    }
    else if ((step == (uint8_t)ADM_ST_STORE) || (step == (uint8_t)ADM_ST_VERIFY) ||
             (step == (uint8_t)ADM_ST_DEL_VERIFY))
    {
        s_adm_deadline = now + ADM_WRITE_TIMEOUT_MS;
    }
    else
    {
        s_adm_deadline = now + ADM_CMD_TIMEOUT_MS;
    }
}

static void adm_scan_start(uint8_t purpose, uint32_t now)
{
    s_adm_purpose = purpose;
    s_adm_idx.covered = 0u;
    s_adm_idx.count = 0u;
    s_adm_idx_page = 0u;
    adm_enter((uint8_t)ADM_ST_IDX, now);
    if (purpose == (uint8_t)ADM_PURPOSE_STORED)
    {
        s_adm_step = (uint8_t)ADM_ST_VERIFY;
    }
    else if (purpose == (uint8_t)ADM_PURPOSE_DEL_POST)
    {
        s_adm_step = (uint8_t)ADM_ST_DEL_VERIFY;
    }
}

static int adm_send(uint8_t *frame, int n, uint32_t now)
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
    /* 每次实际发出命令都重新起算本步等待窗（与 fa_send 更新 s_sent_at 对称）。
     * 录入重发 GenImg（GEN1/WAIT_REL/GEN2）若沿用 adm_enter 时的旧截止，超过首次
     * 500 ms 后下一拍就会立即超时并 flush RX，传感器应答被丢弃，表现为永远“无手指”。 */
    if ((s_adm_step == (uint8_t)ADM_ST_GEN1) || (s_adm_step == (uint8_t)ADM_ST_GEN2) ||
        (s_adm_step == (uint8_t)ADM_ST_WAIT_REL))
    {
        s_adm_deadline = now + ADM_GEN_ATTEMPT_MS;
    }
    else if ((s_adm_step == (uint8_t)ADM_ST_STORE) || (s_adm_step == (uint8_t)ADM_ST_VERIFY) ||
             (s_adm_step == (uint8_t)ADM_ST_DEL_VERIFY))
    {
        s_adm_deadline = now + ADM_WRITE_TIMEOUT_MS;
    }
    else
    {
        s_adm_deadline = now + ADM_CMD_TIMEOUT_MS;
    }
    s_adm_awaiting = 1u;
    s_adm_pending = 0u;
    return 0;
}

static void adm_try_send(uint32_t now)
{
    uint8_t frame[24];
    int n = -1;
    uint8_t is_gen = 0u;

    if ((s_adm_pending == 0u) || (s_adm_awaiting != 0u))
    {
        return;
    }
    if (((s_adm_step == (uint8_t)ADM_ST_GEN1) || (s_adm_step == (uint8_t)ADM_ST_GEN2) ||
         (s_adm_step == (uint8_t)ADM_ST_WAIT_REL)) && (fa_reached(now, s_adm_retry_at) == 0))
    {
        return;
    }

    switch (s_adm_step)
    {
    case ADM_ST_SYS:
        n = fpm10a_cmd_read_sys_para(frame, sizeof(frame));
        break;
    case ADM_ST_IDX:
    case ADM_ST_VERIFY:
    case ADM_ST_DEL_VERIFY:
        n = fpm10a_cmd_read_con_list((uint8_t)s_adm_idx_page, frame, sizeof(frame));
        break;
    case ADM_ST_GEN1:
    case ADM_ST_GEN2:
    case ADM_ST_WAIT_REL:
        n = fpm10a_cmd_gen_img(frame, sizeof(frame));
        is_gen = 1u;
        break;
    case ADM_ST_IMG2TZ1:
        n = fpm10a_cmd_img2tz(1u, frame, sizeof(frame));
        break;
    case ADM_ST_IMG2TZ2:
        n = fpm10a_cmd_img2tz(2u, frame, sizeof(frame));
        break;
    case ADM_ST_REGMODEL:
        n = fpm10a_cmd_reg_model(frame, sizeof(frame));
        break;
    case ADM_ST_STORE:
        n = fpm10a_cmd_store(2u, s_adm_page, frame, sizeof(frame));
        break;
    case ADM_ST_DEL:
        n = fpm10a_cmd_delete(s_adm_page, 1u, frame, sizeof(frame));
        break;
    default:
        n = -1;
        break;
    }

    if (adm_send(frame, n, now) != 0)
    {
        if (is_gen != 0u)
        {
            s_adm_retry_at = now + ADM_GEN_RETRY_MS;
            s_adm_pending = 1u;
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
    }
}

static void adm_handle_index(uint32_t now)
{
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);
    uint16_t occupied = 0u;
    uint16_t p;
    int found = -1;

    if (fpm10a_index_append(&s_adm_idx, s_adm_capacity, (uint8_t)s_adm_idx_page,
                            content, len) != (int)FPM10A_OK)
    {
        adm_finish((uint8_t)FP_ADMIN_FAIL);
        return;
    }
    s_adm_idx_page++;
    if (s_adm_idx.covered < s_adm_capacity)
    {
        s_adm_deadline = now + ADM_CMD_TIMEOUT_MS;
        s_adm_pending = 1u;
        return;
    }
    if (fpm10a_validate_index(s_adm_idx.table, s_adm_capacity, s_adm_idx.count,
                              s_adm_capacity, &occupied) != (int)FPM10A_INDEX_OK)
    {
        adm_finish((uint8_t)FP_ADMIN_FAIL);
        return;
    }

    switch (s_adm_purpose)
    {
    case ADM_PURPOSE_ENROLL:
        for (p = 0u; p < s_adm_capacity; p++)
        {
            if ((s_adm_idx.table[p] == 0u) && (adm_bit_used(p) == 0))
            {
                found = (int)p;
                break;
            }
        }
        if (found < 0)
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL); /* 无空闲页：不覆盖既有模板 */
            break;
        }
        s_adm_page = (uint16_t)found;
        adm_enter((uint8_t)ADM_ST_GEN1, now);
        break;
    case ADM_PURPOSE_STORED:
        if ((s_adm_page < s_adm_capacity) && (s_adm_idx.table[s_adm_page] == 1u))
        {
            adm_finish((uint8_t)FP_ADMIN_OK);
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    case ADM_PURPOSE_DEL_PRE:
        if ((s_adm_page < s_adm_capacity) && (s_adm_idx.table[s_adm_page] == 1u))
        {
            adm_enter((uint8_t)ADM_ST_DEL, now);
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL); /* 模块无该页模板：不虚报删除成功 */
        }
        break;
    case ADM_PURPOSE_DEL_POST:
        if ((s_adm_page < s_adm_capacity) && (s_adm_idx.table[s_adm_page] == 0u))
        {
            adm_finish((uint8_t)FP_ADMIN_OK);
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    default:
        adm_finish((uint8_t)FP_ADMIN_FAIL);
        break;
    }
}

static void adm_handle_frame(uint32_t now)
{
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);
    uint8_t ack = 0u;

    if ((content == NULL) || (len < 1u))
    {
        adm_finish((uint8_t)FP_ADMIN_FAIL);
        return;
    }
    s_adm_awaiting = 0u;
    ack = content[0];

    if ((s_adm_step == (uint8_t)ADM_ST_IDX) || (s_adm_step == (uint8_t)ADM_ST_VERIFY) ||
        (s_adm_step == (uint8_t)ADM_ST_DEL_VERIFY))
    {
        adm_handle_index(now);
        return;
    }

    switch (s_adm_step)
    {
    case ADM_ST_SYS:
    {
        fpm10a_sys_para_t para;
        if ((fpm10a_parse_sys_para(content, len, &ack, &para) == (int)FPM10A_OK) &&
            (ack == (uint8_t)FPM10A_ACK_OK) && (para.capacity >= 1u) &&
            (para.capacity <= (uint16_t)FPM10A_PAGE_COUNT_MAX))
        {
            s_adm_capacity = para.capacity;
            g_fp_auth_capacity = (uint32_t)para.capacity;
            adm_scan_start((s_adm_op == (uint8_t)ADM_OP_ENROLL) ? (uint8_t)ADM_PURPOSE_ENROLL
                                                                : (uint8_t)ADM_PURPOSE_DEL_PRE,
                           now);
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    }
    case ADM_ST_GEN1:
    case ADM_ST_GEN2:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            adm_enter((s_adm_step == (uint8_t)ADM_ST_GEN1) ? (uint8_t)ADM_ST_IMG2TZ1
                                                           : (uint8_t)ADM_ST_IMG2TZ2, now);
        }
        else if ((ack == (uint8_t)FPM10A_ACK_NO_FINGER) || (ack == (uint8_t)FPM10A_ACK_IMG_FAIL))
        {
            s_adm_retry_at = now + ADM_GEN_RETRY_MS;
            s_adm_pending = 1u; /* 等待有效按压，不重复采集 */
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    case ADM_ST_IMG2TZ1:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            s_adm_empty_samples = 0u;
            adm_enter((uint8_t)ADM_ST_WAIT_REL, now);
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    case ADM_ST_WAIT_REL:
        if (ack == (uint8_t)FPM10A_ACK_NO_FINGER)
        {
            s_adm_empty_samples++;
            if (s_adm_empty_samples >= 2u)
            {
                adm_enter((uint8_t)ADM_ST_GEN2, now);
            }
            else
            {
                s_adm_retry_at = now + ADM_GEN_RETRY_MS;
                s_adm_pending = 1u;
            }
        }
        else
        {
            /* 手指仍按着（或图像失败）：保持抬指等待，不进行第二次采集。 */
            s_adm_empty_samples = 0u;
            s_adm_retry_at = now + ADM_GEN_RETRY_MS;
            s_adm_pending = 1u;
        }
        break;
    case ADM_ST_IMG2TZ2:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            adm_enter((uint8_t)ADM_ST_REGMODEL, now);
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    case ADM_ST_REGMODEL:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            adm_enter((uint8_t)ADM_ST_STORE, now);
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    case ADM_ST_STORE:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            adm_scan_start((uint8_t)ADM_PURPOSE_STORED, now); /* 写后只读核对 */
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    case ADM_ST_DEL:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            adm_scan_start((uint8_t)ADM_PURPOSE_DEL_POST, now); /* 删后只读核对 */
        }
        else
        {
            adm_finish((uint8_t)FP_ADMIN_FAIL);
        }
        break;
    default:
        adm_finish((uint8_t)FP_ADMIN_FAIL);
        break;
    }
}

static void adm_drain_rx(uint32_t now)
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
                if ((s_adm_awaiting == 0u) || (accepted != 0) ||
                    (fpm10a_parser_pid(&s_parser) != (uint8_t)FPM10A_PID_ACK) ||
                    (fpm10a_parser_address(&s_parser) != (uint32_t)FP_AUTH_EXPECT_ADDR))
                {
                    continue;
                }
                accepted = 1;
                adm_handle_frame(now);
            }
        }
    }
}

static void adm_check_timeouts(uint32_t now)
{
    if (s_adm_result != (uint8_t)FP_ADMIN_BUSY)
    {
        return;
    }
    if (fa_reached(now, s_adm_op_deadline) != 0)
    {
        adm_finish((uint8_t)FP_ADMIN_TIMEOUT);
        return;
    }
    if ((s_adm_awaiting == 0u) || (fa_reached(now, s_adm_deadline) == 0))
    {
        return;
    }
    if ((s_adm_step == (uint8_t)ADM_ST_GEN1) || (s_adm_step == (uint8_t)ADM_ST_GEN2) ||
        (s_adm_step == (uint8_t)ADM_ST_WAIT_REL))
    {
        s_adm_awaiting = 0u;
        s_adm_retry_at = now + ADM_GEN_RETRY_MS;
        s_adm_pending = 1u;
    }
    else
    {
        /* 写命令超时/结果未知：不做反向操作、不重发，按失败上报。 */
        adm_finish((uint8_t)FP_ADMIN_FAIL);
    }
}

static void adm_begin_common(uint8_t op, uint32_t now, uint32_t timeout_ms)
{
    /* 抢占 USART2 前丢弃认证在途状态，避免管理应答被认证状态机误收。 */
    s_step = (uint8_t)FP_ST_IDLE;
    s_awaiting = 0u;
    s_pending = 0u;
    s_result = (uint8_t)FP_AUTH_NONE;
    s_page = (uint16_t)FP_AUTH_PAGE_NONE;
    bsp_usart2_flush_rx();
    fpm10a_parser_reset(&s_parser);

    s_adm_active = 1u;
    s_adm_op = op;
    s_adm_result = (uint8_t)FP_ADMIN_BUSY;
    s_adm_cancel = 0u;
    s_adm_empty_samples = 0u;
    s_adm_capacity = 0u;
    if (timeout_ms == 0u)
    {
        timeout_ms = ADM_DEFAULT_TOTAL_MS;
    }
    s_adm_op_deadline = now + timeout_ms;
    adm_enter((uint8_t)ADM_ST_SYS, now);
}

int fp_auth_admin_active(void)
{
    return (s_adm_active != 0u) ? 1 : 0;
}

uint8_t fp_auth_admin_stage(void)
{
    if (s_adm_active == 0u)
    {
        return 0u;
    }
    switch (s_adm_step)
    {
    case ADM_ST_SYS: return 1u;
    case ADM_ST_IDX: return 2u;
    case ADM_ST_GEN1: return 3u;
    case ADM_ST_WAIT_REL: return 4u;
    case ADM_ST_GEN2: return 5u;
    case ADM_ST_REGMODEL: return 6u;
    case ADM_ST_STORE: return 7u;
    case ADM_ST_VERIFY: return 8u;
    case ADM_ST_DEL: return 9u;
    case ADM_ST_DEL_VERIFY: return 10u;
    case ADM_ST_IMG2TZ1:
    case ADM_ST_IMG2TZ2: return 3u;
    default: return 0u;
    }
}

void fp_auth_admin_cancel(void)
{
    if ((s_adm_active != 0u) && (s_adm_result == (uint8_t)FP_ADMIN_BUSY))
    {
        s_adm_cancel = 1u;
    }
}

int fp_auth_admin_enroll_begin(const uint8_t *occupied_bits, uint16_t bits_len,
                               uint32_t now_ms, uint32_t timeout_ms)
{
    uint16_t i;

    if (s_adm_active != 0u)
    {
        return FP_ADMIN_ERR_BUSY;
    }
    if (bits_len > FP_ADMIN_BITS_MAX)
    {
        return FP_ADMIN_ERR_ARG;
    }
    if ((occupied_bits == NULL) && (bits_len != 0u))
    {
        return FP_ADMIN_ERR_ARG;
    }
    s_adm_bits_len = bits_len;
    for (i = 0u; i < (uint16_t)FP_ADMIN_BITS_MAX; i++)
    {
        s_adm_bits[i] = (i < bits_len) ? occupied_bits[i] : 0u;
    }
    s_adm_page = 0u;
    adm_begin_common((uint8_t)ADM_OP_ENROLL, now_ms, timeout_ms);
    return 0;
}

static int adm_poll_common(uint32_t now_ms, uint8_t op)
{
    if ((s_adm_active == 0u) || (s_adm_op != op))
    {
        return (int)FP_ADMIN_FAIL;
    }
    if (s_adm_cancel != 0u)
    {
        adm_finish((uint8_t)FP_ADMIN_CANCELLED);
        s_adm_cancel = 0u;
    }
    if (s_adm_result == (uint8_t)FP_ADMIN_BUSY)
    {
        adm_drain_rx(now_ms);
        adm_check_timeouts(now_ms);
        adm_try_send(now_ms);
    }
    if (s_adm_result != (uint8_t)FP_ADMIN_BUSY)
    {
        uint8_t res = s_adm_result;

        s_adm_result = (uint8_t)FP_ADMIN_BUSY;
        s_adm_active = 0u;
        s_adm_step = (uint8_t)ADM_ST_IDLE;
        bsp_usart2_flush_rx();
        fpm10a_parser_reset(&s_parser);
        s_gap_until = now_ms + ADM_RESUME_GAP_MS; /* 管理结束后稍后再恢复认证轮询 */
        return (int)res;
    }
    return (int)FP_ADMIN_BUSY;
}

int fp_auth_admin_enroll_poll(uint32_t now_ms, uint16_t *page_out)
{
    int res;

    if (page_out != NULL)
    {
        *page_out = (uint16_t)FP_AUTH_PAGE_NONE;
    }
    res = adm_poll_common(now_ms, (uint8_t)ADM_OP_ENROLL);
    if ((res == (int)FP_ADMIN_OK) && (page_out != NULL))
    {
        *page_out = s_adm_page;
    }
    return res;
}

int fp_auth_admin_delete_begin(uint16_t page, uint32_t now_ms, uint32_t timeout_ms)
{
    if (s_adm_active != 0u)
    {
        return FP_ADMIN_ERR_BUSY;
    }
    if (page > (uint16_t)FPM10A_PAGE_MAX)
    {
        return FP_ADMIN_ERR_ARG;
    }
    s_adm_bits_len = 0u;
    s_adm_page = page;
    adm_begin_common((uint8_t)ADM_OP_DELETE, now_ms, timeout_ms);
    return 0;
}

int fp_auth_admin_delete_poll(uint32_t now_ms)
{
    return adm_poll_common(now_ms, (uint8_t)ADM_OP_DELETE);
}

#endif /* LOCK_INTEG */
