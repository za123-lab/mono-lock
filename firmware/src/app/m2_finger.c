#ifdef M2_FINGER
/*
 * M2/FW1 FPM10A 指纹验证实现（仅 M2_FINGER 构建路径被 Input 任务调用）。说明见 m2_finger.h。
 * 整个文件受 M2_FINGER 宏保护：默认构建为空翻译单元，不引用 USART2/fpm10a 符号。
 */
#include <stddef.h>
#include <string.h>
#include "h1_io.h"
#include "bsp_usart2.h"
#include "fpm10a.h"
#include "m2_finger.h"

volatile uint32_t g_m2_fp_init_done;
volatile uint32_t g_m2_fp_cmds;
volatile uint32_t g_m2_fp_ok;
volatile uint32_t g_m2_fp_fail;
volatile uint32_t g_m2_fp_timeouts;
volatile uint32_t g_m2_fp_bad_frames;
volatile uint32_t g_m2_fp_late_frames;
volatile uint32_t g_m2_fp_gen_retry;
volatile uint32_t g_m2_fp_tx_frames;
volatile uint32_t g_m2_fp_last_ack;
volatile uint32_t g_m2_fp_last_page;
volatile uint32_t g_m2_fp_last_score;
volatile uint32_t g_m2_fp_capacity;
volatile uint32_t g_m2_fp_used;

#define M2_FP_INIT_LOOP          20U    /* 启动约 200 ms 后初始化 USART2 */
#define M2_FP_LINE_MAX           256U   /* 单行诊断缓冲 */
#define M2_FP_CMD_MAX            64U    /* 控制台行缓冲 */
#define M2_FP_CMD_TIMEOUT_MS     1500U  /* 普通读/处理命令单次超时 */
#define M2_FP_WRITE_TIMEOUT_MS   3000U  /* Store/Delete/Empty 写超时（超时后转索引核对） */
#define M2_FP_FINGER_TIMEOUT_MS  8000U  /* 单次采集指纹总等待时间 */
#define M2_FP_GEN_ATTEMPT_MS     500U   /* 单次 GenImg 等待应答时间，超时后重发 */
#define M2_FP_GEN_RETRY_MS       100U   /* 无手指/取图失败后的重发间隔 */
#define M2_FP_LIST_PAGES_MAX     16U    /* LIST 诊断行最多展示的页号数 */

typedef enum
{
    FP_OP_NONE = 0,
    FP_OP_SYS,
    FP_OP_LIST,
    FP_OP_MATCH,
    FP_OP_ENROLL,
    FP_OP_DELETE,
    FP_OP_EMPTY,
    FP_OP_CANCEL
} fp_op_t;

typedef enum
{
    FP_STEP_NONE = 0,
    FP_STEP_SYS,
    FP_STEP_LIST,
    FP_STEP_MATCH_SYS,
    FP_STEP_MATCH_GEN,
    FP_STEP_MATCH_IMG2TZ,
    FP_STEP_MATCH_SEARCH,
    FP_STEP_ENROLL_GEN1,
    FP_STEP_ENROLL_IMG2TZ1,
    FP_STEP_ENROLL_GEN2,
    FP_STEP_ENROLL_IMG2TZ2,
    FP_STEP_ENROLL_REGMODEL,
    FP_STEP_ENROLL_STORE,
    FP_STEP_ENROLL_VERIFY,
    FP_STEP_DELETE_DEL,
    FP_STEP_DELETE_VERIFY,
    FP_STEP_EMPTY_EMPTY,
    FP_STEP_EMPTY_VERIFY,
    FP_STEP_CANCEL
} fp_step_t;

static fpm10a_parser_t s_parser;
static fp_op_t         s_op;
static fp_step_t       s_step;
static uint16_t        s_page;          /* enroll/delete 目标页 */
static uint16_t        s_capacity;      /* 模块容量（ReadSysPara 或索引表长度） */
static uint32_t        s_deadline;      /* 当前步骤总截止（GEN 步骤为采集总截止） */
static uint32_t        s_sent_at;       /* 最近一次发出命令的时刻 */
static uint32_t        s_retry_at;      /* GEN 重发时刻 */
static uint8_t         s_awaiting;      /* 1=当前命令等待应答 */
static uint8_t         s_verify_reason; /* 0=正常写入后复核，1=写超时后核对 */
static char            s_line[M2_FP_LINE_MAX];

static uint8_t         s_cmd[M2_FP_CMD_MAX];
static uint16_t        s_cmd_len;
static uint8_t         s_cmd_overflow;

/* ---------------- 诊断行格式化（不引入 stdio/snprintf） ---------------- */

typedef struct
{
    char  *buf;
    size_t cap;
    size_t pos;
} fp_line_t;

static void ln_reset(fp_line_t *l, char *buf, size_t cap)
{
    l->buf = buf;
    l->cap = cap;
    l->pos = 0u;
    if ((buf != NULL) && (cap > 0u))
    {
        buf[0] = '\0';
    }
}

static void ln_ch(fp_line_t *l, char c)
{
    if ((l->buf != NULL) && ((l->pos + 1u) < l->cap))
    {
        l->buf[l->pos] = c;
        l->buf[l->pos + 1u] = '\0';
    }
    l->pos++;
}

static void ln_str(fp_line_t *l, const char *s)
{
    while (*s != '\0')
    {
        ln_ch(l, *s);
        s++;
    }
}

static void ln_u32(fp_line_t *l, uint32_t v)
{
    char digits[10];
    uint32_t n = 0u;

    if (v == 0u)
    {
        ln_ch(l, '0');
        return;
    }
    while ((v > 0u) && (n < (uint32_t)sizeof(digits)))
    {
        digits[n] = (char)('0' + (char)(v % 10u));
        n++;
        v /= 10u;
    }
    while (n > 0u)
    {
        n--;
        ln_ch(l, digits[n]);
    }
}

static void ln_ack(fp_line_t *l, uint8_t ack)
{
    static const char hex[] = "0123456789ABCDEF";

    ln_str(l, "0x");
    ln_ch(l, hex[(ack >> 4) & 0x0Fu]);
    ln_ch(l, hex[ack & 0x0Fu]);
    ln_ch(l, '(');
    ln_str(l, fpm10a_ack_name(ack));
    ln_ch(l, ')');
}

static void fp_reply(const char *text)
{
    size_t len = strlen(text);

    if (len > 0u)
    {
        (void)bsp_uart1_send_heartbeat((const uint8_t *)text, (uint32_t)len);
    }
}

static const char *fp_op_name(fp_op_t op)
{
    switch (op)
    {
    case FP_OP_SYS:
        return "SYS";
    case FP_OP_LIST:
        return "LIST";
    case FP_OP_MATCH:
        return "MATCH";
    case FP_OP_ENROLL:
        return "ENROLL";
    case FP_OP_DELETE:
        return "DEL";
    case FP_OP_EMPTY:
        return "EMPTY";
    case FP_OP_CANCEL:
        return "CANCEL";
    default:
        return "FP";
    }
}

static const char *fp_step_name(fp_step_t st)
{
    switch (st)
    {
    case FP_STEP_SYS:
        return "sys";
    case FP_STEP_LIST:
        return "list";
    case FP_STEP_MATCH_SYS:
        return "sys";
    case FP_STEP_MATCH_GEN:
        return "gen";
    case FP_STEP_MATCH_IMG2TZ:
        return "img2tz";
    case FP_STEP_MATCH_SEARCH:
        return "search";
    case FP_STEP_ENROLL_GEN1:
        return "gen1";
    case FP_STEP_ENROLL_IMG2TZ1:
        return "img2tz1";
    case FP_STEP_ENROLL_GEN2:
        return "gen2";
    case FP_STEP_ENROLL_IMG2TZ2:
        return "img2tz2";
    case FP_STEP_ENROLL_REGMODEL:
        return "regmodel";
    case FP_STEP_ENROLL_STORE:
        return "store";
    case FP_STEP_ENROLL_VERIFY:
        return "verify";
    case FP_STEP_DELETE_DEL:
        return "delete";
    case FP_STEP_DELETE_VERIFY:
        return "verify";
    case FP_STEP_EMPTY_EMPTY:
        return "empty";
    case FP_STEP_EMPTY_VERIFY:
        return "verify";
    case FP_STEP_CANCEL:
        return "cancel";
    default:
        return "none";
    }
}

static int fp_step_is_gen(fp_step_t st)
{
    return (st == FP_STEP_MATCH_GEN) || (st == FP_STEP_ENROLL_GEN1) ||
           (st == FP_STEP_ENROLL_GEN2);
}

static int fp_reached(uint32_t now, uint32_t deadline)
{
    return ((int32_t)(now - deadline)) >= 0;
}

/* ---------------- 命令状态管理 ---------------- */

static void fp_op_end(int ok)
{
    s_op = FP_OP_NONE;
    s_step = FP_STEP_NONE;
    s_awaiting = 0u;
    if (ok != 0)
    {
        g_m2_fp_ok++;
    }
    else
    {
        g_m2_fp_fail++;
    }
}

static void fp_fail_ack(uint8_t ack)
{
    fp_line_t l;

    ln_reset(&l, s_line, sizeof(s_line));
    ln_str(&l, "FP ");
    ln_str(&l, fp_op_name(s_op));
    ln_str(&l, " FAIL stage=");
    ln_str(&l, fp_step_name(s_step));
    ln_str(&l, " ack=");
    ln_ack(&l, ack);
    ln_str(&l, "\r\n");
    fp_reply(s_line);
    fp_op_end(0);
}

static void fp_fail_timeout(void)
{
    fp_line_t l;

    ln_reset(&l, s_line, sizeof(s_line));
    ln_str(&l, "FP ");
    ln_str(&l, fp_op_name(s_op));
    ln_str(&l, " FAIL timeout stage=");
    ln_str(&l, fp_step_name(s_step));
    ln_str(&l, "\r\n");
    fp_reply(s_line);
    fp_op_end(0);
}

static void fp_fail_parse(void)
{
    fp_line_t l;

    ln_reset(&l, s_line, sizeof(s_line));
    ln_str(&l, "FP ");
    ln_str(&l, fp_op_name(s_op));
    ln_str(&l, " FAIL parse stage=");
    ln_str(&l, fp_step_name(s_step));
    ln_str(&l, "\r\n");
    fp_reply(s_line);
    fp_op_end(0);
}

static void fp_fail_send(void)
{
    fp_line_t l;

    ln_reset(&l, s_line, sizeof(s_line));
    ln_str(&l, "FP ");
    ln_str(&l, fp_op_name(s_op));
    ln_str(&l, " FAIL send stage=");
    ln_str(&l, fp_step_name(s_step));
    ln_str(&l, "\r\n");
    fp_reply(s_line);
    fp_op_end(0);
}

/* 组帧并发出当前步骤命令；先清残留接收与半帧，防止旧响应混入。 */
static int fp_send_step_cmd(uint32_t now)
{
    uint8_t frame[24];
    int n = -1;

    switch (s_step)
    {
    case FP_STEP_SYS:
    case FP_STEP_MATCH_SYS:
        n = fpm10a_cmd_read_sys_para(frame, sizeof(frame));
        break;
    case FP_STEP_LIST:
    case FP_STEP_ENROLL_VERIFY:
    case FP_STEP_DELETE_VERIFY:
    case FP_STEP_EMPTY_VERIFY:
        n = fpm10a_cmd_read_con_list(frame, sizeof(frame));
        break;
    case FP_STEP_MATCH_GEN:
    case FP_STEP_ENROLL_GEN1:
    case FP_STEP_ENROLL_GEN2:
        n = fpm10a_cmd_gen_img(frame, sizeof(frame));
        break;
    case FP_STEP_MATCH_IMG2TZ:
    case FP_STEP_ENROLL_IMG2TZ1:
        n = fpm10a_cmd_img2tz(1u, frame, sizeof(frame));
        break;
    case FP_STEP_ENROLL_IMG2TZ2:
        n = fpm10a_cmd_img2tz(2u, frame, sizeof(frame));
        break;
    case FP_STEP_MATCH_SEARCH:
    {
        uint16_t count = s_capacity;

        if (count == 0u)
        {
            count = (uint16_t)FPM10A_PAGE_COUNT_MAX;
        }
        if (count > (uint16_t)FPM10A_PAGE_COUNT_MAX)
        {
            count = (uint16_t)FPM10A_PAGE_COUNT_MAX;
        }
        n = fpm10a_cmd_search(1u, 0u, count, frame, sizeof(frame));
        break;
    }
    case FP_STEP_ENROLL_REGMODEL:
        n = fpm10a_cmd_reg_model(frame, sizeof(frame));
        break;
    case FP_STEP_ENROLL_STORE:
        n = fpm10a_cmd_store(1u, s_page, frame, sizeof(frame));
        break;
    case FP_STEP_DELETE_DEL:
        n = fpm10a_cmd_delete(s_page, 1u, frame, sizeof(frame));
        break;
    case FP_STEP_EMPTY_EMPTY:
        n = fpm10a_cmd_empty(frame, sizeof(frame));
        break;
    case FP_STEP_CANCEL:
        n = fpm10a_cmd_cancel(frame, sizeof(frame));
        break;
    default:
        n = -1;
        break;
    }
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
    g_m2_fp_tx_frames++;
    return 0;
}

static void fp_enter_step(fp_step_t st, uint32_t now)
{
    s_step = st;
    s_awaiting = 0u;
    if (fp_step_is_gen(st) != 0)
    {
        s_deadline = now + (uint32_t)M2_FP_FINGER_TIMEOUT_MS;
    }
    else if ((st == FP_STEP_ENROLL_STORE) || (st == FP_STEP_DELETE_DEL) ||
             (st == FP_STEP_EMPTY_EMPTY))
    {
        s_deadline = now + (uint32_t)M2_FP_WRITE_TIMEOUT_MS;
    }
    else
    {
        s_deadline = now + (uint32_t)M2_FP_CMD_TIMEOUT_MS;
    }
    if (fp_send_step_cmd(now) != 0)
    {
        fp_fail_send();
    }
}

static void fp_start_op(fp_op_t op, fp_step_t first, uint32_t now)
{
    s_op = op;
    g_m2_fp_cmds++;
    fp_enter_step(first, now);
}

/* ---------------- 应答处理 ---------------- */

static void fp_add_pages(fp_line_t *l, const uint8_t *table, uint16_t table_len)
{
    uint16_t i;
    uint32_t shown = 0u;
    uint32_t more = 0u;

    for (i = 0u; i < table_len; i++)
    {
        if (table[i] == 1u)
        {
            if (shown < (uint32_t)M2_FP_LIST_PAGES_MAX)
            {
                if (shown > 0u)
                {
                    ln_ch(l, ',');
                }
                ln_u32(l, (uint32_t)i);
                shown++;
            }
            else
            {
                more++;
            }
        }
    }
    if (shown == 0u)
    {
        ln_ch(l, '-');
    }
    if (more > 0u)
    {
        ln_str(l, ",+");
        ln_u32(l, more);
    }
}

static void fp_handle_con_list(const uint8_t *content, uint16_t len)
{
    uint8_t ack = 0u;
    uint16_t count = 0u;
    const uint8_t *table = NULL;
    uint16_t table_len = 0u;
    int rc;

    rc = fpm10a_parse_con_list(content, len, &ack, &count, &table, &table_len);
    if (rc != (int)FPM10A_OK)
    {
        fp_fail_parse();
        return;
    }
    g_m2_fp_last_ack = (uint32_t)ack;
    if (ack != (uint8_t)FPM10A_ACK_OK)
    {
        fp_fail_ack(ack);
        return;
    }
    s_capacity = table_len;
    g_m2_fp_capacity = (uint32_t)table_len;
    g_m2_fp_used = (uint32_t)count;

    if (s_step == FP_STEP_LIST)
    {
        fp_line_t l;

        ln_reset(&l, s_line, sizeof(s_line));
        ln_str(&l, "FP LIST OK count=");
        ln_u32(&l, (uint32_t)count);
        ln_str(&l, " used=");
        ln_u32(&l, (uint32_t)fpm10a_con_list_used(table, table_len));
        ln_str(&l, " pages=");
        fp_add_pages(&l, table, table_len);
        ln_str(&l, "\r\n");
        fp_reply(s_line);
        fp_op_end(1);
        return;
    }

    if (s_step == FP_STEP_ENROLL_VERIFY)
    {
        fp_line_t l;
        int used = fpm10a_con_list_page_used(table, table_len, s_page);

        ln_reset(&l, s_line, sizeof(s_line));
        if (s_verify_reason == 0u)
        {
            if (used == 1)
            {
                ln_str(&l, "FP ENROLL OK page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " count=");
                ln_u32(&l, (uint32_t)count);
                ln_str(&l, "\r\n");
                fp_reply(s_line);
                fp_op_end(1);
            }
            else
            {
                ln_str(&l, "FP ENROLL FAIL stage=verify page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " present=0\r\n");
                fp_reply(s_line);
                fp_op_end(0);
            }
        }
        else
        {
            if (used == 1)
            {
                ln_str(&l, "FP ENROLL WARN page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " timeout present=1\r\n");
            }
            else
            {
                ln_str(&l, "FP ENROLL FAIL page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " timeout present=0\r\n");
            }
            fp_reply(s_line);
            fp_op_end(0);
        }
        return;
    }

    if (s_step == FP_STEP_DELETE_VERIFY)
    {
        fp_line_t l;
        int used = fpm10a_con_list_page_used(table, table_len, s_page);

        ln_reset(&l, s_line, sizeof(s_line));
        if (s_verify_reason == 0u)
        {
            if (used == 0)
            {
                ln_str(&l, "FP DEL OK page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " count=");
                ln_u32(&l, (uint32_t)count);
                ln_str(&l, "\r\n");
                fp_reply(s_line);
                fp_op_end(1);
            }
            else
            {
                ln_str(&l, "FP DEL FAIL stage=verify page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " present=1\r\n");
                fp_reply(s_line);
                fp_op_end(0);
            }
        }
        else
        {
            if (used == 0)
            {
                ln_str(&l, "FP DEL WARN page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " timeout present=0\r\n");
            }
            else
            {
                ln_str(&l, "FP DEL FAIL page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " timeout present=1\r\n");
            }
            fp_reply(s_line);
            fp_op_end(0);
        }
        return;
    }

    /* FP_STEP_EMPTY_VERIFY */
    {
        fp_line_t l;

        ln_reset(&l, s_line, sizeof(s_line));
        if (s_verify_reason == 0u)
        {
            if ((count == 0u) && (fpm10a_con_list_used(table, table_len) == 0u))
            {
                ln_str(&l, "FP EMPTY OK count=0\r\n");
                fp_reply(s_line);
                fp_op_end(1);
            }
            else
            {
                ln_str(&l, "FP EMPTY FAIL count=");
                ln_u32(&l, (uint32_t)count);
                ln_str(&l, " used=");
                ln_u32(&l, (uint32_t)fpm10a_con_list_used(table, table_len));
                ln_str(&l, "\r\n");
                fp_reply(s_line);
                fp_op_end(0);
            }
        }
        else
        {
            if (count == 0u)
            {
                ln_str(&l, "FP EMPTY WARN timeout count=0\r\n");
            }
            else
            {
                ln_str(&l, "FP EMPTY FAIL timeout count=");
                ln_u32(&l, (uint32_t)count);
                ln_str(&l, "\r\n");
            }
            fp_reply(s_line);
            fp_op_end(0);
        }
    }
}

static void fp_handle_response(const uint8_t *content, uint16_t len, uint32_t now)
{
    uint8_t ack;
    fp_line_t l;

    if ((content == NULL) || (len < 1u))
    {
        g_m2_fp_bad_frames++;
        return;
    }
    ack = content[0];
    g_m2_fp_last_ack = (uint32_t)ack;
    s_awaiting = 0u; /* 本次等待已收到应答；后续步骤/重发会重新置位 */

    switch (s_step)
    {
    case FP_STEP_SYS:
    case FP_STEP_MATCH_SYS:
    {
        fpm10a_sys_para_t para;
        uint8_t ack2 = 0u;

        if (fpm10a_parse_sys_para(content, len, &ack2, &para) != (int)FPM10A_OK)
        {
            fp_fail_parse();
            break;
        }
        g_m2_fp_last_ack = (uint32_t)ack2;
        if (ack2 != (uint8_t)FPM10A_ACK_OK)
        {
            fp_fail_ack(ack2);
            break;
        }
        s_capacity = para.capacity;
        g_m2_fp_capacity = (uint32_t)para.capacity;
        if (s_step == FP_STEP_MATCH_SYS)
        {
            if (s_capacity == 0u)
            {
                fp_reply("FP MATCH FAIL cap=0\r\n");
                fp_op_end(0);
            }
            else
            {
                fp_enter_step(FP_STEP_MATCH_GEN, now);
            }
        }
        else
        {
            ln_reset(&l, s_line, sizeof(s_line));
            ln_str(&l, "FP SYS OK cap=");
            ln_u32(&l, (uint32_t)para.capacity);
            ln_str(&l, " sec=");
            ln_u32(&l, (uint32_t)para.security_level);
            ln_str(&l, " pkt=");
            ln_u32(&l, (uint32_t)para.packet_size);
            ln_str(&l, " baud=");
            ln_u32(&l, (uint32_t)para.baud_setting);
            ln_str(&l, "\r\n");
            fp_reply(s_line);
            fp_op_end(1);
        }
        break;
    }
    case FP_STEP_MATCH_GEN:
    case FP_STEP_ENROLL_GEN1:
    case FP_STEP_ENROLL_GEN2:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            if (s_step == FP_STEP_MATCH_GEN)
            {
                fp_enter_step(FP_STEP_MATCH_IMG2TZ, now);
            }
            else if (s_step == FP_STEP_ENROLL_GEN1)
            {
                fp_enter_step(FP_STEP_ENROLL_IMG2TZ1, now);
            }
            else
            {
                fp_enter_step(FP_STEP_ENROLL_IMG2TZ2, now);
            }
        }
        else if ((ack == (uint8_t)FPM10A_ACK_NO_FINGER) ||
                 (ack == (uint8_t)FPM10A_ACK_IMG_FAIL))
        {
            /* 无手指/取图失败：不判失败，按间隔重发 GenImg，总等待受 s_deadline 限制。 */
            g_m2_fp_gen_retry++;
            s_retry_at = now + (uint32_t)M2_FP_GEN_RETRY_MS;
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    case FP_STEP_MATCH_IMG2TZ:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            fp_enter_step(FP_STEP_MATCH_SEARCH, now);
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    case FP_STEP_ENROLL_IMG2TZ1:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            fp_enter_step(FP_STEP_ENROLL_GEN2, now);
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    case FP_STEP_ENROLL_IMG2TZ2:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            fp_enter_step(FP_STEP_ENROLL_REGMODEL, now);
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    case FP_STEP_MATCH_SEARCH:
    {
        uint8_t ack2 = 0u;
        uint16_t page = 0u;
        uint16_t score = 0u;

        if (fpm10a_parse_search(content, len, &ack2, &page, &score) != (int)FPM10A_OK)
        {
            fp_fail_parse();
            break;
        }
        g_m2_fp_last_ack = (uint32_t)ack2;
        if (ack2 != (uint8_t)FPM10A_ACK_OK)
        {
            fp_fail_ack(ack2);
            break;
        }
        g_m2_fp_last_page = (uint32_t)page;
        g_m2_fp_last_score = (uint32_t)score;
        ln_reset(&l, s_line, sizeof(s_line));
        ln_str(&l, "FP MATCH OK page=");
        ln_u32(&l, (uint32_t)page);
        ln_str(&l, " score=");
        ln_u32(&l, (uint32_t)score);
        ln_str(&l, "\r\n");
        fp_reply(s_line);
        fp_op_end(1);
        break;
    }
    case FP_STEP_ENROLL_REGMODEL:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            fp_enter_step(FP_STEP_ENROLL_STORE, now);
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    case FP_STEP_ENROLL_STORE:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            s_verify_reason = 0u;
            fp_enter_step(FP_STEP_ENROLL_VERIFY, now);
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    case FP_STEP_DELETE_DEL:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            s_verify_reason = 0u;
            fp_enter_step(FP_STEP_DELETE_VERIFY, now);
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    case FP_STEP_EMPTY_EMPTY:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            s_verify_reason = 0u;
            fp_enter_step(FP_STEP_EMPTY_VERIFY, now);
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    case FP_STEP_LIST:
    case FP_STEP_ENROLL_VERIFY:
    case FP_STEP_DELETE_VERIFY:
    case FP_STEP_EMPTY_VERIFY:
        fp_handle_con_list(content, len);
        break;
    case FP_STEP_CANCEL:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            fp_reply("FP CANCEL OK\r\n");
            fp_op_end(1);
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;
    default:
        fp_fail_parse();
        break;
    }
}

/* ---------------- 超时/重发/收包 ---------------- */

static void fp_handle_timeout(uint32_t now)
{
    g_m2_fp_timeouts++;
    if (s_step == FP_STEP_ENROLL_STORE)
    {
        /* 写超时：禁止重发 Store，改读索引核对；结果用 WARN 标明确认丢失。 */
        s_verify_reason = 1u;
        fp_enter_step(FP_STEP_ENROLL_VERIFY, now);
        return;
    }
    if (s_step == FP_STEP_DELETE_DEL)
    {
        s_verify_reason = 1u;
        fp_enter_step(FP_STEP_DELETE_VERIFY, now);
        return;
    }
    if (s_step == FP_STEP_EMPTY_EMPTY)
    {
        s_verify_reason = 1u;
        fp_enter_step(FP_STEP_EMPTY_VERIFY, now);
        return;
    }
    fp_fail_timeout();
}

static void fp_drain_rx(uint32_t now)
{
    uint8_t tmp[32];
    uint32_t n;
    uint32_t i;

    while ((n = bsp_usart2_read(tmp, (uint32_t)sizeof(tmp))) > 0u)
    {
        for (i = 0u; i < n; i++)
        {
            fpm10a_feed_t r = fpm10a_parser_feed(&s_parser, tmp[i]);

            if (r == FPM10A_FEED_FRAME)
            {
                if ((s_op == FP_OP_NONE) || (s_awaiting == 0u))
                {
                    g_m2_fp_late_frames++;
                }
                else if (fpm10a_parser_pid(&s_parser) != (uint8_t)FPM10A_PID_ACK)
                {
                    g_m2_fp_bad_frames++;
                }
                else
                {
                    fp_handle_response(fpm10a_parser_content(&s_parser),
                                       fpm10a_parser_content_len(&s_parser), now);
                }
            }
            else if (r < 0)
            {
                g_m2_fp_bad_frames++;
            }
        }
    }
}

static void fp_run(uint32_t now)
{
    if (s_op == FP_OP_NONE)
    {
        return;
    }
    if (s_awaiting != 0u)
    {
        if (fp_step_is_gen(s_step) != 0)
        {
            if ((uint32_t)(now - s_sent_at) >= (uint32_t)M2_FP_GEN_ATTEMPT_MS)
            {
                s_awaiting = 0u;
                if (fp_reached(now, s_deadline) != 0)
                {
                    fp_fail_timeout();
                    return;
                }
                g_m2_fp_gen_retry++;
                s_retry_at = now + (uint32_t)M2_FP_GEN_RETRY_MS;
            }
        }
        else if (fp_reached(now, s_deadline) != 0)
        {
            fp_handle_timeout(now);
            return;
        }
    }
    else if (fp_step_is_gen(s_step) != 0)
    {
        if (fp_reached(now, s_deadline) != 0)
        {
            fp_fail_timeout();
            return;
        }
        if (fp_reached(now, s_retry_at) != 0)
        {
            if (fp_send_step_cmd(now) != 0)
            {
                fp_fail_send();
            }
        }
    }
}

/* ---------------- USART1 控制台命令 ---------------- */

static int fp_cmd_is(const uint8_t *s, uint16_t n, const char *lit)
{
    uint16_t i = 0u;

    while (lit[i] != '\0')
    {
        if ((i >= n) || (s[i] != (uint8_t)lit[i]))
        {
            return 0;
        }
        i++;
    }
    return (i == n) ? 1 : 0;
}

/* 匹配 "<cmd> <page>"，page 为 0..999 十进制，允许前后多余空格。 */
static int fp_cmd_page(const uint8_t *s, uint16_t n, const char *cmd, uint16_t *page)
{
    uint16_t i = 0u;
    uint16_t digits = 0u;
    uint32_t v = 0u;
    uint8_t saw_space = 0u;

    while (cmd[i] != '\0')
    {
        if ((i >= n) || (s[i] != (uint8_t)cmd[i]))
        {
            return 0;
        }
        i++;
    }
    while ((i < n) && (s[i] == (uint8_t)' '))
    {
        saw_space = 1u;
        i++;
    }
    if (saw_space == 0u)
    {
        return 0;
    }
    while ((i < n) && (s[i] >= (uint8_t)'0') && (s[i] <= (uint8_t)'9'))
    {
        v = (v * 10u) + (uint32_t)(s[i] - (uint8_t)'0');
        digits++;
        i++;
        if ((digits > 4u) || (v > (uint32_t)FPM10A_PAGE_MAX))
        {
            return 0;
        }
    }
    if (digits == 0u)
    {
        return 0;
    }
    while ((i < n) && (s[i] == (uint8_t)' '))
    {
        i++;
    }
    if (i != n)
    {
        return 0;
    }
    *page = (uint16_t)v;
    return 1;
}

static void fp_handle_line(const uint8_t *line, uint16_t len, uint32_t now)
{
    uint16_t s = 0u;
    uint16_t e = len;
    uint16_t page = 0u;
    const uint8_t *t;

    while ((s < e) && (line[s] == (uint8_t)' '))
    {
        s++;
    }
    while ((e > s) && (line[e - 1u] == (uint8_t)' '))
    {
        e--;
    }
    if (s == e)
    {
        return;
    }
    t = &line[s];
    len = (uint16_t)(e - s);

    if (s_op != FP_OP_NONE)
    {
        fp_reply("FP BUSY\r\n");
        return;
    }
    if (fp_cmd_is(t, len, "help") != 0)
    {
        fp_reply("FP CMDS: info list match enroll <page> delete <page> empty cancel\r\n");
    }
    else if (fp_cmd_is(t, len, "info") != 0)
    {
        fp_start_op(FP_OP_SYS, FP_STEP_SYS, now);
    }
    else if (fp_cmd_is(t, len, "list") != 0)
    {
        fp_start_op(FP_OP_LIST, FP_STEP_LIST, now);
    }
    else if (fp_cmd_is(t, len, "match") != 0)
    {
        fp_start_op(FP_OP_MATCH, FP_STEP_MATCH_SYS, now);
    }
    else if (fp_cmd_is(t, len, "empty") != 0)
    {
        fp_start_op(FP_OP_EMPTY, FP_STEP_EMPTY_EMPTY, now);
    }
    else if (fp_cmd_is(t, len, "cancel") != 0)
    {
        fp_start_op(FP_OP_CANCEL, FP_STEP_CANCEL, now);
    }
    else if (fp_cmd_page(t, len, "enroll", &page) != 0)
    {
        if ((s_capacity != 0u) && (page >= s_capacity))
        {
            fp_reply("FP BAD page out of capacity\r\n");
            return;
        }
        s_page = page;
        fp_start_op(FP_OP_ENROLL, FP_STEP_ENROLL_GEN1, now);
    }
    else if (fp_cmd_page(t, len, "delete", &page) != 0)
    {
        if ((s_capacity != 0u) && (page >= s_capacity))
        {
            fp_reply("FP BAD page out of capacity\r\n");
            return;
        }
        s_page = page;
        fp_start_op(FP_OP_DELETE, FP_STEP_DELETE_DEL, now);
    }
    else
    {
        fp_reply("FP BAD\r\n");
    }
}

static void fp_console(uint32_t now)
{
    uint8_t tmp[32];
    uint32_t n;
    uint32_t i;

    n = bsp_uart1_read_rx(tmp, (uint32_t)sizeof(tmp));
    for (i = 0u; i < n; i++)
    {
        uint8_t b = tmp[i];

        if (b == (uint8_t)'\r')
        {
            continue;
        }
        if (b == (uint8_t)'\n')
        {
            if (s_cmd_overflow != 0u)
            {
                fp_reply("FP BAD line too long\r\n");
            }
            else
            {
                fp_handle_line(s_cmd, s_cmd_len, now);
            }
            s_cmd_len = 0u;
            s_cmd_overflow = 0u;
        }
        else if (s_cmd_overflow == 0u)
        {
            if (s_cmd_len < (uint16_t)(M2_FP_CMD_MAX - 1u))
            {
                s_cmd[s_cmd_len] = b;
                s_cmd_len++;
            }
            else
            {
                s_cmd_overflow = 1u;
            }
        }
    }
}

/* ---------------- 入口 ---------------- */

void m2_finger_loop(uint32_t loopn, uint32_t now_ms)
{
    if (loopn < (uint32_t)M2_FP_INIT_LOOP)
    {
        return;
    }
    if (loopn == (uint32_t)M2_FP_INIT_LOOP)
    {
        bsp_usart2_init();
        fpm10a_parser_init(&s_parser);
        s_op = FP_OP_NONE;
        s_step = FP_STEP_NONE;
        s_page = 0u;
        s_capacity = 0u;
        s_deadline = 0u;
        s_sent_at = 0u;
        s_retry_at = 0u;
        s_awaiting = 0u;
        s_verify_reason = 0u;
        s_cmd_len = 0u;
        s_cmd_overflow = 0u;
        g_m2_fp_init_done = 1u;
        fp_reply("FP READY\r\n");
    }

    fp_drain_rx(now_ms);
    fp_run(now_ms);
    fp_console(now_ms);
}
#endif /* M2_FINGER */
