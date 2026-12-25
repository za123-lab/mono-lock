#ifdef M2_FINGER
/*
 * M2/FW1 FPM10A 指纹验证实现（仅 M2_FINGER 构建路径被 Input 任务调用）。说明见 m2_finger.h。
 * 整个文件受 M2_FINGER 宏保护：默认构建为空翻译单元，不引用 USART2/fpm10a 符号。
 *
 * 机整改要点（docs/22 F01~F07、docs/23 第 3~7 节）：
 *   - 单任务、单在途命令、延后发送：回调只设置下一步（pending），禁止在应答处理里直接发下一帧；
 *     循环末尾最多发送一条命令，且未排空/未就绪时不发。
 *   - 接收入口先做超时（按处理时刻 fp_reached）、PID、地址、期望形状检查，只接纳本次等待的一个 ACK。
 *   - 容量只取本次有效 ReadSysPara（1..1000）；索引经 fpm10a_validate_index 统一校验，未知即拒写。
 *   - 写前复查与写后核对分离：写命令发送前二次校验意图与目标，写后可只读核对，绝不自动重发或反向删除。
 *   - 录入在两次采集之间插入抬指等待（WAIT_RELEASE），受录入总期限约束。
 *   - 终态用静态待发缓冲，遇 TX-BUSY 下轮重试，提示行不覆盖终态。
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
#define M2_FP_FINGER_TIMEOUT_MS  8000U  /* 单次采集/抬指等待总时间 */
#define M2_FP_GEN_ATTEMPT_MS     500U   /* 单次 GenImg 等待应答时间，超时后重试 */
#define M2_FP_GEN_RETRY_MS       100U   /* 无手指/取图失败/抬指仍按下的重发间隔 */
#define M2_FP_ENROLL_TOTAL_MS    30000U /* 录入操作总期限（从接受命令起，重试不续期） */
#define M2_FP_LIST_PAGES_MAX     16U    /* LIST 诊断行最多展示的页号数 */
#define M2_FP_EXPECT_ADDR        0xFFFFFFFFUL /* 应答目标地址（模拟固定值；实物寻址规则待 H1 核实） */

typedef enum
{
    FP_OP_NONE = 0,
    FP_OP_SYS,
    FP_OP_LIST,
    FP_OP_MATCH,
    FP_OP_ENROLL,
    FP_OP_DELETE,
    FP_OP_EMPTY
} fp_op_t;

typedef enum
{
    FP_STEP_NONE = 0,
    FP_STEP_SYS,             /* info：读系统参数 */
    FP_STEP_LIST_SYS,        /* list：先读系统参数取可信容量 */
    FP_STEP_LIST,            /* list：读索引并展示 */
    FP_STEP_MATCH_SYS,       /* match：读系统参数 */
    FP_STEP_MATCH_GEN,       /* match：采集一次 */
    FP_STEP_MATCH_IMG2TZ,    /* match：生成特征 */
    FP_STEP_MATCH_SEARCH,    /* match：搜索 */
    FP_STEP_WRITE_SYS,       /* 写操作：读系统参数取可信容量 */
    FP_STEP_WRITE_PREFLIGHT, /* 写操作：写前读索引确认目标状态 */
    FP_STEP_ENROLL_GEN1,
    FP_STEP_ENROLL_IMG2TZ1,
    FP_STEP_ENROLL_WAIT_RELEASE, /* 抬指等待 */
    FP_STEP_ENROLL_GEN2,
    FP_STEP_ENROLL_IMG2TZ2,
    FP_STEP_ENROLL_REGMODEL,
    FP_STEP_ENROLL_RECHECK,      /* 合并后再次读索引确认目标仍空闲（写前复查） */
    FP_STEP_ENROLL_STORE,
    FP_STEP_ENROLL_VERIFY,
    FP_STEP_DELETE_DEL,
    FP_STEP_DELETE_VERIFY,
    FP_STEP_EMPTY_EMPTY,
    FP_STEP_EMPTY_VERIFY
} fp_step_t;

typedef enum
{
    FP_WRITE_NONE = 0,
    FP_WRITE_ISSUED = 1,   /* 写命令已尝试发送，结果未知/在途 */
    FP_WRITE_VERIFYING = 2 /* 正在只读核对 */
} fp_write_phase_t;

static fpm10a_parser_t  s_parser;
static fp_op_t          s_op;
static fp_step_t        s_step;
static uint16_t         s_page;          /* enroll/delete 目标页 */
static uint16_t         s_capacity;      /* 可信容量（仅本次有效 ReadSysPara，1..1000） */
static uint8_t          s_cap_valid;     /* 1=容量可信 */
static uint32_t         s_deadline;      /* 当前步骤截止 */
static uint32_t         s_op_deadline;   /* 整个操作截止（仅录入用） */
static uint32_t         s_sent_at;       /* 最近一次发出命令的时刻 */
static uint32_t         s_retry_at;      /* GenImg 重发允许时刻 */
static uint8_t          s_awaiting;      /* 1=已发命令等待应答 */
static uint8_t          s_pending;       /* 1=已排定下一步、尚未发送 */
static uint8_t          s_verify_reason; /* 0=正常写后核对，1=写超时/结果不明后只读核对 */
static uint8_t          s_cancel;        /* 1=已请求撤销当前操作 */
static uint8_t          s_write_phase;   /* fp_write_phase_t */
static uint8_t          s_unresolved;    /* 1=写结果未核清，受影响页需隔离 */
static uint16_t         s_match_start;   /* 本次 Search 起点 */
static uint16_t         s_match_count;   /* 本次 Search 数量 */

/* 写前检查快照：仅代表「当前操作最后一次通过检查」。任一变化即作废。 */
static uint8_t          s_pre_valid;
static fp_op_t          s_pre_op;
static uint16_t         s_pre_page;
static uint16_t         s_pre_cap;
static uint8_t          s_pre_used;      /* 目标页在写前索引中的占用值（0/1） */

static char             s_line[M2_FP_LINE_MAX];
static char             s_term[M2_FP_LINE_MAX];   /* 终态待发缓冲（独立槽） */
static char             s_prompt[M2_FP_LINE_MAX]; /* 提示待发缓冲 */
static uint8_t          s_term_pending;
static uint8_t          s_prompt_pending;

static uint8_t          s_cmd[M2_FP_CMD_MAX];
static uint16_t         s_cmd_len;
static uint8_t          s_cmd_overflow;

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

/* 终态：复制文本到独立槽，等待 flush 移交。 */
static void fp_term(const char *text)
{
    size_t len = strlen(text);

    if (len >= (size_t)M2_FP_LINE_MAX)
    {
        len = (size_t)M2_FP_LINE_MAX - 1u;
    }
    memcpy(s_term, text, len);
    s_term[len] = '\0';
    s_term_pending = 1u;
}

/* 提示：终态未移交前不覆盖终态。 */
static void fp_prompt(const char *text)
{
    size_t len;

    if (s_term_pending != 0u)
    {
        return;
    }
    len = strlen(text);
    if (len >= (size_t)M2_FP_LINE_MAX)
    {
        len = (size_t)M2_FP_LINE_MAX - 1u;
    }
    memcpy(s_prompt, text, len);
    s_prompt[len] = '\0';
    s_prompt_pending = 1u;
}

/* 循环末尾尝试移交一条待发行；TX-BUSY 下轮重试，FAILED 计数丢弃。 */
static void fp_flush(void)
{
    bsp_uart1_tx_result_t r;

    if (s_term_pending != 0u)
    {
        r = bsp_uart1_send_heartbeat((const uint8_t *)s_term, (uint32_t)strlen(s_term));
        if (r == BSP_UART1_TX_ACCEPTED)
        {
            s_term_pending = 0u;
        }
        else if (r == BSP_UART1_TX_FAILED)
        {
            s_term_pending = 0u;
        }
        return; /* 终态优先，未移交前不送提示 */
    }
    if (s_prompt_pending != 0u)
    {
        r = bsp_uart1_send_heartbeat((const uint8_t *)s_prompt, (uint32_t)strlen(s_prompt));
        if (r == BSP_UART1_TX_ACCEPTED)
        {
            s_prompt_pending = 0u;
        }
        else if (r == BSP_UART1_TX_FAILED)
        {
            s_prompt_pending = 0u;
        }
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
    default:
        return "FP";
    }
}

static const char *fp_step_name(fp_step_t st)
{
    switch (st)
    {
    case FP_STEP_SYS:
    case FP_STEP_MATCH_SYS:
    case FP_STEP_LIST_SYS:
    case FP_STEP_WRITE_SYS:
        return "sys";
    case FP_STEP_LIST:
        return "list";
    case FP_STEP_MATCH_GEN:
        return "gen";
    case FP_STEP_MATCH_IMG2TZ:
        return "img2tz";
    case FP_STEP_MATCH_SEARCH:
        return "search";
    case FP_STEP_WRITE_PREFLIGHT:
        return "preflight";
    case FP_STEP_ENROLL_GEN1:
        return "gen1";
    case FP_STEP_ENROLL_IMG2TZ1:
        return "img2tz1";
    case FP_STEP_ENROLL_WAIT_RELEASE:
        return "wait_release";
    case FP_STEP_ENROLL_GEN2:
        return "gen2";
    case FP_STEP_ENROLL_IMG2TZ2:
        return "img2tz2";
    case FP_STEP_ENROLL_REGMODEL:
        return "regmodel";
    case FP_STEP_ENROLL_RECHECK:
        return "recheck";
    case FP_STEP_ENROLL_STORE:
        return "store";
    case FP_STEP_ENROLL_VERIFY:
    case FP_STEP_DELETE_VERIFY:
    case FP_STEP_EMPTY_VERIFY:
        return "verify";
    case FP_STEP_DELETE_DEL:
        return "delete";
    case FP_STEP_EMPTY_EMPTY:
        return "empty";
    default:
        return "none";
    }
}

/* 使用 GenImg 的步骤（采集与抬指等待）：8s 采集期 + 500ms 单次尝试 + 100ms 重试。 */
static int fp_step_is_gen(fp_step_t st)
{
    return (st == FP_STEP_MATCH_GEN) || (st == FP_STEP_ENROLL_GEN1) ||
           (st == FP_STEP_ENROLL_GEN2) || (st == FP_STEP_ENROLL_WAIT_RELEASE);
}

static int fp_step_is_write(fp_step_t st)
{
    return (st == FP_STEP_ENROLL_STORE) || (st == FP_STEP_DELETE_DEL) ||
           (st == FP_STEP_EMPTY_EMPTY);
}

static int fp_step_is_conlist(fp_step_t st)
{
    return (st == FP_STEP_LIST) || (st == FP_STEP_WRITE_PREFLIGHT) ||
           (st == FP_STEP_ENROLL_RECHECK) || (st == FP_STEP_ENROLL_VERIFY) ||
           (st == FP_STEP_DELETE_VERIFY) || (st == FP_STEP_EMPTY_VERIFY);
}

/* 无符号回绕安全：now 到达或越过 deadline（含等于）返回真。 */
static int fp_reached(uint32_t now, uint32_t deadline)
{
    return ((int32_t)(now - deadline)) >= 0;
}

static fp_step_t fp_verify_step(void)
{
    if (s_op == FP_OP_ENROLL)
    {
        return FP_STEP_ENROLL_VERIFY;
    }
    if (s_op == FP_OP_DELETE)
    {
        return FP_STEP_DELETE_VERIFY;
    }
    if (s_op == FP_OP_EMPTY)
    {
        return FP_STEP_EMPTY_VERIFY;
    }
    return FP_STEP_NONE;
}

/* ---------------- 操作/步骤管理 ---------------- */

static void fp_op_end(int ok)
{
    s_op = FP_OP_NONE;
    s_step = FP_STEP_NONE;
    s_awaiting = 0u;
    s_pending = 0u;
    s_cancel = 0u;
    s_write_phase = FP_WRITE_NONE;
    s_pre_valid = 0u;
    s_verify_reason = 0u;
    if (ok != 0)
    {
        g_m2_fp_ok++;
    }
    else
    {
        g_m2_fp_fail++;
    }
}

static void fp_enter_step(fp_step_t st, uint32_t now)
{
    s_step = st;
    s_awaiting = 0u;
    s_pending = 1u;
    if (fp_step_is_gen(st) != 0)
    {
        s_deadline = now + (uint32_t)M2_FP_FINGER_TIMEOUT_MS;
        if ((s_op == FP_OP_ENROLL) && (s_op_deadline != 0u) &&
            (fp_reached(s_deadline, s_op_deadline) != 0))
        {
            s_deadline = s_op_deadline; /* 采集期不得越过录入总期限 */
        }
        s_retry_at = now; /* 首次立即发送；重试再改到 now+100 */
    }
    else if (fp_step_is_write(st) != 0)
    {
        s_deadline = now + (uint32_t)M2_FP_WRITE_TIMEOUT_MS;
    }
    else
    {
        s_deadline = now + (uint32_t)M2_FP_CMD_TIMEOUT_MS;
    }
}

static void fp_start_op(fp_op_t op, fp_step_t first, uint32_t now)
{
    s_op = op;
    g_m2_fp_cmds++;
    s_cancel = 0u;
    s_write_phase = FP_WRITE_NONE;
    s_unresolved = 0u;
    s_pre_valid = 0u;
    s_verify_reason = 0u;
    s_op_deadline = (op == FP_OP_ENROLL) ? (now + (uint32_t)M2_FP_ENROLL_TOTAL_MS) : 0u;
    fp_enter_step(first, now);
}

/* ---------------- 终态诊断 ---------------- */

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
    fp_term(s_line);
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
    fp_term(s_line);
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
    fp_term(s_line);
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
    fp_term(s_line);
    fp_op_end(0);
}

/* 写前条件不满足或撤销后拒绝写：不发破坏性命令。 */
static void fp_write_refused(void)
{
    fp_line_t l;

    ln_reset(&l, s_line, sizeof(s_line));
    ln_str(&l, "FP ");
    ln_str(&l, fp_op_name(s_op));
    ln_str(&l, " FAIL stage=");
    ln_str(&l, fp_step_name(s_step));
    ln_str(&l, " refused\r\n");
    fp_term(s_line);
    fp_op_end(0);
}

/* ---------------- 组帧并延后发送（循环末尾调用） ---------------- */

static int fp_build_step(uint8_t *frame, size_t cap)
{
    int n = -1;

    switch (s_step)
    {
    case FP_STEP_SYS:
    case FP_STEP_LIST_SYS:
    case FP_STEP_MATCH_SYS:
    case FP_STEP_WRITE_SYS:
        n = fpm10a_cmd_read_sys_para(frame, cap);
        break;
    case FP_STEP_LIST:
    case FP_STEP_WRITE_PREFLIGHT:
    case FP_STEP_ENROLL_RECHECK:
    case FP_STEP_ENROLL_VERIFY:
    case FP_STEP_DELETE_VERIFY:
    case FP_STEP_EMPTY_VERIFY:
        n = fpm10a_cmd_read_con_list(frame, cap);
        break;
    case FP_STEP_MATCH_GEN:
    case FP_STEP_ENROLL_GEN1:
    case FP_STEP_ENROLL_GEN2:
    case FP_STEP_ENROLL_WAIT_RELEASE:
        n = fpm10a_cmd_gen_img(frame, cap);
        break;
    case FP_STEP_MATCH_IMG2TZ:
    case FP_STEP_ENROLL_IMG2TZ1:
        n = fpm10a_cmd_img2tz(1u, frame, cap);
        break;
    case FP_STEP_ENROLL_IMG2TZ2:
        n = fpm10a_cmd_img2tz(2u, frame, cap);
        break;
    case FP_STEP_MATCH_SEARCH:
        n = fpm10a_cmd_search(1u, s_match_start, s_match_count, frame, cap);
        break;
    case FP_STEP_ENROLL_REGMODEL:
        n = fpm10a_cmd_reg_model(frame, cap);
        break;
    case FP_STEP_ENROLL_STORE:
        n = fpm10a_cmd_store(1u, s_page, frame, cap);
        break;
    case FP_STEP_DELETE_DEL:
        n = fpm10a_cmd_delete(s_page, 1u, frame, cap);
        break;
    case FP_STEP_EMPTY_EMPTY:
        n = fpm10a_cmd_empty(frame, cap);
        break;
    default:
        n = -1;
        break;
    }
    return n;
}

/* 写命令发送前的严格条件（复用 preflight 快照）。 */
static int fp_write_allowed(void)
{
    if (s_cancel != 0u)
    {
        return 0;
    }
    if (s_write_phase != (uint8_t)FP_WRITE_NONE)
    {
        return 0;
    }
    if (s_unresolved != 0u)
    {
        return 0;
    }
    if (s_pre_valid == 0u)
    {
        return 0;
    }
    if ((s_pre_op != s_op) || (s_pre_cap != s_capacity))
    {
        return 0;
    }
    if (s_step == FP_STEP_ENROLL_STORE)
    {
        if ((s_pre_page != s_page) || (s_pre_used != 0u))
        {
            return 0;
        }
    }
    else if (s_step == FP_STEP_DELETE_DEL)
    {
        if ((s_pre_page != s_page) || (s_pre_used != 1u))
        {
            return 0;
        }
    }
    else /* EMPTY：需容量可信 */
    {
        if (s_cap_valid == 0u)
        {
            return 0;
        }
    }
    return 1;
}

static void fp_try_send(uint32_t now)
{
    uint8_t frame[24];
    int n;

    if ((s_op == FP_OP_NONE) || (s_pending == 0u) || (s_awaiting != 0u))
    {
        return;
    }
    /* GenImg 重试间隔未到：本轮不发。 */
    if ((fp_step_is_gen(s_step) != 0) && (fp_reached(now, s_retry_at) == 0))
    {
        return;
    }
    if (fp_step_is_write(s_step) != 0)
    {
        if (fp_write_allowed() == 0)
        {
            fp_write_refused();
            return;
        }
        /* 消耗 preflight、保存快照并标记已发出（可能已生效）。 */
        s_pre_valid = 0u;
        s_write_phase = (uint8_t)FP_WRITE_ISSUED;
        s_unresolved = 1u;
    }

    n = fp_build_step(frame, sizeof(frame));
    if (n <= 0)
    {
        if (fp_step_is_write(s_step) != 0)
        {
            s_verify_reason = 1u;
            s_write_phase = (uint8_t)FP_WRITE_VERIFYING;
            fp_enter_step(fp_verify_step(), now);
        }
        else
        {
            fp_fail_send();
        }
        return;
    }
    bsp_usart2_flush_rx();
    fpm10a_parser_reset(&s_parser);
    if (bsp_usart2_send(frame, (uint32_t)n) != 0)
    {
        if (fp_step_is_write(s_step) != 0)
        {
            /* 写命令发送结果不明：禁止普通重试，转只读核对。 */
            s_verify_reason = 1u;
            s_write_phase = (uint8_t)FP_WRITE_VERIFYING;
            fp_enter_step(fp_verify_step(), now);
        }
        else
        {
            fp_fail_send();
        }
        return;
    }
    s_sent_at = now;
    s_awaiting = 1u;
    s_pending = 0u;
    g_m2_fp_tx_frames++;
}

/* ---------------- 应答形状检查与处理 ---------------- */

/* 期望形状：错误确认码只要求 1 字节；成功确认码按步骤要求最小长度。 */
static int fp_shape_ok(fp_step_t st, uint8_t ack, uint16_t len)
{
    if (len < 1u)
    {
        return 0;
    }
    if (ack != (uint8_t)FPM10A_ACK_OK)
    {
        return 1; /* 合法错误码交错误分支处理 */
    }
    switch (st)
    {
    case FP_STEP_SYS:
    case FP_STEP_LIST_SYS:
    case FP_STEP_MATCH_SYS:
    case FP_STEP_WRITE_SYS:
        return (len >= 17u) ? 1 : 0;
    case FP_STEP_MATCH_SEARCH:
        return (len >= 5u) ? 1 : 0;
    default:
        if (fp_step_is_conlist(st) != 0)
        {
            return (len >= 3u) ? 1 : 0;
        }
        return 1;
    }
}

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


/* 通用 conlist 校验失败时的终态（区分索引未知）。 */
static void fp_fail_index(const char *op)
{
    fp_line_t l;

    ln_reset(&l, s_line, sizeof(s_line));
    ln_str(&l, "FP ");
    ln_str(&l, op);
    ln_str(&l, " FAIL stage=");
    ln_str(&l, fp_step_name(s_step));
    ln_str(&l, " index-unknown\r\n");
    fp_term(s_line);
    fp_op_end(0);
}

static void fp_handle_sys(uint32_t now)
{
    fpm10a_sys_para_t para;
    uint8_t ack = 0u;
    fp_line_t l;
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);

    if (fpm10a_parse_sys_para(content, len, &ack, &para) != (int)FPM10A_OK)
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

    if (s_step == FP_STEP_SYS) /* info */
    {
        if ((para.capacity >= 1u) && (para.capacity <= (uint16_t)FPM10A_PAGE_COUNT_MAX))
        {
            s_capacity = para.capacity;
            s_cap_valid = 1u;
            g_m2_fp_capacity = (uint32_t)para.capacity;
        }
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
        fp_term(s_line);
        fp_op_end(1);
        return;
    }

    /* 其余都是需要可信容量 1..1000 的读/写流程 */
    if ((para.capacity < 1u) || (para.capacity > (uint16_t)FPM10A_PAGE_COUNT_MAX))
    {
        ln_reset(&l, s_line, sizeof(s_line));
        ln_str(&l, "FP ");
        ln_str(&l, fp_op_name(s_op));
        ln_str(&l, " FAIL cap invalid\r\n");
        fp_term(s_line);
        fp_op_end(0);
        return;
    }
    s_capacity = para.capacity;
    s_cap_valid = 1u;
    g_m2_fp_capacity = (uint32_t)para.capacity;

    if (s_step == FP_STEP_LIST_SYS)
    {
        fp_enter_step(FP_STEP_LIST, now);
    }
    else if (s_step == FP_STEP_MATCH_SYS)
    {
        s_match_start = 0u;
        s_match_count = s_capacity;
        fp_enter_step(FP_STEP_MATCH_GEN, now);
    }
    else /* WRITE_SYS */
    {
        fp_enter_step(FP_STEP_WRITE_PREFLIGHT, now);
    }
}

static void fp_handle_list(uint32_t now)
{
    uint8_t ack = 0u;
    uint16_t count = 0u;
    const uint8_t *table = NULL;
    uint16_t table_len = 0u;
    uint16_t occ = 0u;
    fp_line_t l;
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);

    if (fpm10a_parse_con_list(content, len, &ack, &count, &table, &table_len) != (int)FPM10A_OK)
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
    if (fpm10a_validate_index(table, table_len, count, s_capacity, &occ) != (int)FPM10A_INDEX_OK)
    {
        fp_fail_index("LIST");
        return;
    }
    g_m2_fp_used = (uint32_t)count;
    ln_reset(&l, s_line, sizeof(s_line));
    ln_str(&l, "FP LIST OK count=");
    ln_u32(&l, (uint32_t)count);
    ln_str(&l, " used=");
    ln_u32(&l, (uint32_t)occ);
    ln_str(&l, " pages=");
    fp_add_pages(&l, table, table_len);
    ln_str(&l, "\r\n");
    fp_term(s_line);
    fp_op_end(1);
    (void)now;
}

static void fp_handle_preflight(uint32_t now)
{
    uint8_t ack = 0u;
    uint16_t count = 0u;
    const uint8_t *table = NULL;
    uint16_t table_len = 0u;
    uint16_t occ = 0u;
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);
    fp_line_t l;

    if (fpm10a_parse_con_list(content, len, &ack, &count, &table, &table_len) != (int)FPM10A_OK)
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
    if (fpm10a_validate_index(table, table_len, count, s_capacity, &occ) != (int)FPM10A_INDEX_OK)
    {
        fp_fail_index(fp_op_name(s_op));
        return;
    }

    if (s_op == FP_OP_ENROLL)
    {
        if (s_page >= s_capacity) /* 目标越界 */
        {
            fp_fail_index("ENROLL");
            return;
        }
        if (table[s_page] != 0u) /* 目标已占用：不得采图/写入 */
        {
            ln_reset(&l, s_line, sizeof(s_line));
            ln_str(&l, "FP ENROLL FAIL page=");
            ln_u32(&l, (uint32_t)s_page);
            ln_str(&l, " occupied\r\n");
            fp_term(s_line);
            fp_op_end(0);
            return;
        }
        s_pre_valid = 1u;
        s_pre_op = FP_OP_ENROLL;
        s_pre_page = s_page;
        s_pre_cap = s_capacity;
        s_pre_used = 0u;
        fp_enter_step(FP_STEP_ENROLL_GEN1, now);
    }
    else if (s_op == FP_OP_DELETE)
    {
        if (s_page >= s_capacity)
        {
            fp_fail_index("DEL");
            return;
        }
        if (table[s_page] != 1u) /* 目标本来就没有：不发 Delete */
        {
            ln_reset(&l, s_line, sizeof(s_line));
            ln_str(&l, "FP DEL FAIL page=");
            ln_u32(&l, (uint32_t)s_page);
            ln_str(&l, " not-present\r\n");
            fp_term(s_line);
            fp_op_end(0);
            return;
        }
        s_pre_valid = 1u;
        s_pre_op = FP_OP_DELETE;
        s_pre_page = s_page;
        s_pre_cap = s_capacity;
        s_pre_used = 1u;
        fp_enter_step(FP_STEP_DELETE_DEL, now);
    }
    else /* EMPTY */
    {
        s_pre_valid = 1u;
        s_pre_op = FP_OP_EMPTY;
        s_pre_page = 0u;
        s_pre_cap = s_capacity;
        s_pre_used = 0u;
        fp_enter_step(FP_STEP_EMPTY_EMPTY, now);
    }
}

static void fp_handle_recheck(uint32_t now)
{
    uint8_t ack = 0u;
    uint16_t count = 0u;
    const uint8_t *table = NULL;
    uint16_t table_len = 0u;
    uint16_t occ = 0u;
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);
    fp_line_t l;

    if (fpm10a_parse_con_list(content, len, &ack, &count, &table, &table_len) != (int)FPM10A_OK)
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
    if (fpm10a_validate_index(table, table_len, count, s_capacity, &occ) != (int)FPM10A_INDEX_OK)
    {
        fp_fail_index("ENROLL");
        return;
    }
    if ((s_page >= s_capacity) || (table[s_page] != 0u))
    {
        ln_reset(&l, s_line, sizeof(s_line));
        ln_str(&l, "FP ENROLL FAIL page=");
        ln_u32(&l, (uint32_t)s_page);
        ln_str(&l, " changed\r\n");
        fp_term(s_line);
        fp_op_end(0);
        return;
    }
    /* 复查通过：刷新写前快照，进入 STORE。 */
    s_pre_valid = 1u;
    s_pre_op = FP_OP_ENROLL;
    s_pre_page = s_page;
    s_pre_cap = s_capacity;
    s_pre_used = 0u;
    fp_enter_step(FP_STEP_ENROLL_STORE, now);
}

static void fp_handle_verify(uint32_t now)
{
    uint8_t ack = 0u;
    uint16_t count = 0u;
    const uint8_t *table = NULL;
    uint16_t table_len = 0u;
    uint16_t occ = 0u;
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);
    fp_line_t l;
    int used;
    int timeout = (s_verify_reason != 0u);

    if (fpm10a_parse_con_list(content, len, &ack, &count, &table, &table_len) != (int)FPM10A_OK)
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
    if (fpm10a_validate_index(table, table_len, count, s_capacity, &occ) != (int)FPM10A_INDEX_OK)
    {
        /* 核对索引不可信：写结果未知，隔离受影响页，禁止报成功。 */
        fp_fail_index(fp_op_name(s_op));
        return;
    }
    g_m2_fp_used = (uint32_t)count;

    if (s_step == FP_STEP_EMPTY_VERIFY)
    {
        int empty = ((count == 0u) && (occ == 0u)) ? 1 : 0;
        ln_reset(&l, s_line, sizeof(s_line));
        if (empty != 0)
        {
            if (timeout != 0)
            {
                ln_str(&l, "FP EMPTY WARN timeout count=0\r\n");
            }
            else
            {
                ln_str(&l, "FP EMPTY OK count=0\r\n");
            }
            fp_term(s_line);
            fp_op_end((timeout != 0) ? 0 : 1);
        }
        else
        {
            ln_str(&l, timeout != 0 ? "FP EMPTY FAIL timeout count=" : "FP EMPTY FAIL count=");
            ln_u32(&l, (uint32_t)count);
            ln_str(&l, " used=");
            ln_u32(&l, (uint32_t)occ);
            ln_str(&l, "\r\n");
            fp_term(s_line);
            s_unresolved = 1u;
            fp_op_end(0);
        }
        return;
    }

    used = (int)table[s_page];

    if (s_step == FP_STEP_ENROLL_VERIFY)
    {
        ln_reset(&l, s_line, sizeof(s_line));
        if (used == 1)
        {
            if (timeout != 0)
            {
                ln_str(&l, "FP ENROLL WARN page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " timeout present=1\r\n");
                fp_term(s_line);
                fp_op_end(0);
            }
            else
            {
                ln_str(&l, "FP ENROLL OK page=");
                ln_u32(&l, (uint32_t)s_page);
                ln_str(&l, " count=");
                ln_u32(&l, (uint32_t)count);
                ln_str(&l, "\r\n");
                fp_term(s_line);
                s_unresolved = 0u;
                fp_op_end(1);
            }
        }
        else
        {
            ln_str(&l, timeout != 0 ? "FP ENROLL FAIL page=" : "FP ENROLL FAIL page=");
            ln_u32(&l, (uint32_t)s_page);
            ln_str(&l, timeout != 0 ? " timeout present=0\r\n" : " present=0\r\n");
            fp_term(s_line);
            s_unresolved = (timeout != 0) ? 1u : 0u;
            fp_op_end(0);
        }
        return;
    }

    /* FP_STEP_DELETE_VERIFY */
    ln_reset(&l, s_line, sizeof(s_line));
    if (used == 0)
    {
        if (timeout != 0)
        {
            ln_str(&l, "FP DEL WARN page=");
            ln_u32(&l, (uint32_t)s_page);
            ln_str(&l, " timeout present=0\r\n");
            fp_term(s_line);
            fp_op_end(0);
        }
        else
        {
            ln_str(&l, "FP DEL OK page=");
            ln_u32(&l, (uint32_t)s_page);
            ln_str(&l, " count=");
            ln_u32(&l, (uint32_t)count);
            ln_str(&l, "\r\n");
            fp_term(s_line);
            s_unresolved = 0u;
            fp_op_end(1);
        }
    }
    else
    {
        ln_str(&l, timeout != 0 ? "FP DEL FAIL page=" : "FP DEL FAIL page=");
        ln_u32(&l, (uint32_t)s_page);
        ln_str(&l, timeout != 0 ? " timeout present=1\r\n" : " present=1\r\n");
        fp_term(s_line);
        s_unresolved = (timeout != 0) ? 1u : 0u;
        fp_op_end(0);
    }
    (void)now;
}

/* 处理一个已通过形状检查的 ACK（s_awaiting 仍为 1）。 */
static void fp_handle_response(uint32_t now)
{
    uint8_t ack = 0u;
    const uint8_t *content = fpm10a_parser_content(&s_parser);
    uint16_t len = fpm10a_parser_content_len(&s_parser);
    fp_line_t l;

    if ((content == NULL) || (len < 1u))
    {
        g_m2_fp_bad_frames++;
        return;
    }
    ack = content[0];
    if (fp_shape_ok(s_step, ack, len) == 0)
    {
        g_m2_fp_bad_frames++; /* 形状不符：不推进、不清 awaiting、不刷新期限 */
        return;
    }
    s_awaiting = 0u;
    g_m2_fp_last_ack = (uint32_t)ack;

    switch (s_step)
    {
    case FP_STEP_SYS:
    case FP_STEP_LIST_SYS:
    case FP_STEP_MATCH_SYS:
    case FP_STEP_WRITE_SYS:
        fp_handle_sys(now);
        break;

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
        else if ((ack == (uint8_t)FPM10A_ACK_NO_FINGER) || (ack == (uint8_t)FPM10A_ACK_IMG_FAIL))
        {
            g_m2_fp_gen_retry++;
            s_retry_at = now + (uint32_t)M2_FP_GEN_RETRY_MS;
            s_pending = 1u; /* 同一采集步骤稍后重发 */
        }
        else
        {
            fp_fail_ack(ack);
        }
        break;

    case FP_STEP_ENROLL_WAIT_RELEASE:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            /* 手指仍在：按间隔继续 GenImg，禁止进入第二次提取。 */
            g_m2_fp_gen_retry++;
            s_retry_at = now + (uint32_t)M2_FP_GEN_RETRY_MS;
            s_pending = 1u;
        }
        else if (ack == (uint8_t)FPM10A_ACK_NO_FINGER)
        {
            fp_prompt("FP ENROLL press again\r\n");
            fp_enter_step(FP_STEP_ENROLL_GEN2, now);
        }
        else if (ack == (uint8_t)FPM10A_ACK_IMG_FAIL)
        {
            g_m2_fp_gen_retry++;
            s_retry_at = now + (uint32_t)M2_FP_GEN_RETRY_MS;
            s_pending = 1u;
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
            fp_prompt("FP ENROLL release finger\r\n");
            fp_enter_step(FP_STEP_ENROLL_WAIT_RELEASE, now);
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
        uint8_t a2 = 0u;
        uint16_t page = 0u;
        uint16_t score = 0u;
        int ok_range;

        if (fpm10a_parse_search(content, len, &a2, &page, &score) != (int)FPM10A_OK)
        {
            fp_fail_parse();
            break;
        }
        g_m2_fp_last_ack = (uint32_t)a2;
        if (a2 != (uint8_t)FPM10A_ACK_OK)
        {
            fp_fail_ack(a2);
            break;
        }
        ok_range = (page >= s_match_start) &&
                   (((uint32_t)page - (uint32_t)s_match_start) < (uint32_t)s_match_count) &&
                   (page < s_capacity) &&
                   (page <= (uint16_t)FPM10A_PAGE_MAX);
        ln_reset(&l, s_line, sizeof(s_line));
        if (ok_range != 0)
        {
            g_m2_fp_last_page = (uint32_t)page;
            g_m2_fp_last_score = (uint32_t)score;
            ln_str(&l, "FP MATCH OK page=");
            ln_u32(&l, (uint32_t)page);
            ln_str(&l, " score=");
            ln_u32(&l, (uint32_t)score);
            ln_str(&l, "\r\n");
            fp_term(s_line);
            fp_op_end(1);
        }
        else
        {
            ln_str(&l, "FP MATCH FAIL page out of range=");
            ln_u32(&l, (uint32_t)page);
            ln_str(&l, "\r\n");
            fp_term(s_line);
            fp_op_end(0);
        }
        break;
    }

    case FP_STEP_ENROLL_REGMODEL:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            fp_enter_step(FP_STEP_ENROLL_RECHECK, now);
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
            s_write_phase = (uint8_t)FP_WRITE_VERIFYING;
            fp_enter_step(FP_STEP_ENROLL_VERIFY, now);
        }
        else
        {
            /* 模块明确拒绝：未写入，清未决后按错误分支。 */
            s_write_phase = (uint8_t)FP_WRITE_NONE;
            s_unresolved = 0u;
            fp_fail_ack(ack);
        }
        break;

    case FP_STEP_DELETE_DEL:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            s_verify_reason = 0u;
            s_write_phase = (uint8_t)FP_WRITE_VERIFYING;
            fp_enter_step(FP_STEP_DELETE_VERIFY, now);
        }
        else
        {
            s_write_phase = (uint8_t)FP_WRITE_NONE;
            s_unresolved = 0u;
            fp_fail_ack(ack);
        }
        break;

    case FP_STEP_EMPTY_EMPTY:
        if (ack == (uint8_t)FPM10A_ACK_OK)
        {
            s_verify_reason = 0u;
            s_write_phase = (uint8_t)FP_WRITE_VERIFYING;
            fp_enter_step(FP_STEP_EMPTY_VERIFY, now);
        }
        else
        {
            s_write_phase = (uint8_t)FP_WRITE_NONE;
            s_unresolved = 0u;
            fp_fail_ack(ack);
        }
        break;

    case FP_STEP_LIST:
        fp_handle_list(now);
        break;

    case FP_STEP_WRITE_PREFLIGHT:
        fp_handle_preflight(now);
        break;

    case FP_STEP_ENROLL_RECHECK:
        fp_handle_recheck(now);
        break;

    case FP_STEP_ENROLL_VERIFY:
    case FP_STEP_DELETE_VERIFY:
    case FP_STEP_EMPTY_VERIFY:
        fp_handle_verify(now);
        break;

    default:
        fp_fail_parse();
        break;
    }
}

/* ---------------- 超时与收包 ---------------- */

static void fp_handle_timeout(uint32_t now)
{
    g_m2_fp_timeouts++;
    if (fp_step_is_write(s_step) != 0)
    {
        /* 写超时：禁止重发，改只读核对；结果用 WARN 标明确认丢失。 */
        s_verify_reason = 1u;
        s_write_phase = (uint8_t)FP_WRITE_VERIFYING;
        fp_enter_step(fp_verify_step(), now);
        return;
    }
    fp_fail_timeout();
}

static void fp_check_timeouts(uint32_t now)
{
    if (s_op == FP_OP_NONE)
    {
        return;
    }
    /* 录入总期限：未进入写阶段就判超时；已进入写/核对阶段则交由写超时处理。 */
    if ((s_op == FP_OP_ENROLL) && (s_write_phase == (uint8_t)FP_WRITE_NONE) &&
        (fp_reached(now, s_op_deadline) != 0))
    {
        fp_fail_timeout();
        return;
    }

    if (s_awaiting == 0u)
    {
        return; /* 待发由 fp_try_send 处理，重发时间由 s_retry_at 门控 */
    }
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
            s_pending = 1u;
        }
    }
    else if (fp_reached(now, s_deadline) != 0)
    {
        fp_handle_timeout(now);
    }
}

static void fp_drain_rx(uint32_t now)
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
                if ((s_op == FP_OP_NONE) || (s_awaiting == 0u) || (accepted != 0))
                {
                    g_m2_fp_late_frames++;
                }
                else if (fpm10a_parser_pid(&s_parser) != (uint8_t)FPM10A_PID_ACK)
                {
                    g_m2_fp_bad_frames++;
                }
                else if (fpm10a_parser_address(&s_parser) != (uint32_t)M2_FP_EXPECT_ADDR)
                {
                    g_m2_fp_bad_frames++; /* 非目标地址：只计数，不推进、不刷新期限 */
                }
                else
                {
                    accepted = 1; /* 每轮只接纳一个期望应答 */
                    fp_handle_response(now);
                }
            }
            else if (r < 0)
            {
                g_m2_fp_bad_frames++;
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

/* 处理 cancel（无论忙闲）：写前撤销、写后只读核对、空闲提示。 */
static void fp_do_cancel(uint32_t now)
{
    fp_line_t l;

    if (s_op == FP_OP_NONE)
    {
        fp_prompt("FP IDLE no operation\r\n");
        return;
    }
    if (s_write_phase == (uint8_t)FP_WRITE_ISSUED)
    {
        /* 写已尝试发送：标记撤销、保持原页，进入单次只读核对；不重发写。 */
        s_cancel = 1u;
        s_awaiting = 0u;
        s_pending = 0u;
        s_verify_reason = 1u;
        s_write_phase = (uint8_t)FP_WRITE_VERIFYING;
        fp_enter_step(fp_verify_step(), now);
        return;
    }
    if (s_write_phase == (uint8_t)FP_WRITE_VERIFYING)
    {
        s_cancel = 1u; /* 已在核对：不启动第二次核对 */
        return;
    }
    /* 写前阶段（采集/合并/查表）：先撤销 pending、结束操作，绝不发 Store。 */
    ln_reset(&l, s_line, sizeof(s_line));
    ln_str(&l, "FP ");
    ln_str(&l, fp_op_name(s_op));
    ln_str(&l, " FAIL stage=");
    ln_str(&l, fp_step_name(s_step));
    ln_str(&l, " cancelled\r\n");
    fp_term(s_line);
    fp_op_end(0);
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

    /* cancel 优先，不受忙碌影响 */
    if (fp_cmd_is(t, len, "cancel") != 0)
    {
        fp_do_cancel(now);
        return;
    }
    if (s_op != FP_OP_NONE)
    {
        fp_prompt("FP BUSY\r\n");
        return;
    }
    if (fp_cmd_is(t, len, "help") != 0)
    {
        fp_prompt("FP CMDS: info list match enroll <page> delete <page> empty cancel\r\n");
    }
    else if (fp_cmd_is(t, len, "info") != 0)
    {
        fp_start_op(FP_OP_SYS, FP_STEP_SYS, now);
    }
    else if (fp_cmd_is(t, len, "list") != 0)
    {
        fp_start_op(FP_OP_LIST, FP_STEP_LIST_SYS, now);
    }
    else if (fp_cmd_is(t, len, "match") != 0)
    {
        fp_start_op(FP_OP_MATCH, FP_STEP_MATCH_SYS, now);
    }
    else if (fp_cmd_is(t, len, "empty") != 0)
    {
        fp_start_op(FP_OP_EMPTY, FP_STEP_WRITE_SYS, now);
    }
    else if (fp_cmd_page(t, len, "enroll", &page) != 0)
    {
        s_page = page;
        fp_start_op(FP_OP_ENROLL, FP_STEP_WRITE_SYS, now);
    }
    else if (fp_cmd_page(t, len, "delete", &page) != 0)
    {
        s_page = page;
        fp_start_op(FP_OP_DELETE, FP_STEP_WRITE_SYS, now);
    }
    else
    {
        fp_prompt("FP BAD\r\n");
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
                fp_prompt("FP BAD line too long\r\n");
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
        s_cap_valid = 0u;
        s_deadline = 0u;
        s_op_deadline = 0u;
        s_sent_at = 0u;
        s_retry_at = 0u;
        s_awaiting = 0u;
        s_pending = 0u;
        s_verify_reason = 0u;
        s_cancel = 0u;
        s_write_phase = (uint8_t)FP_WRITE_NONE;
        s_unresolved = 0u;
        s_match_start = 0u;
        s_match_count = 0u;
        s_pre_valid = 0u;
        s_pre_op = FP_OP_NONE;
        s_pre_page = 0u;
        s_pre_cap = 0u;
        s_pre_used = 0u;
        s_term_pending = 0u;
        s_prompt_pending = 0u;
        s_cmd_len = 0u;
        s_cmd_overflow = 0u;
        g_m2_fp_init_done = 1u;
        fp_prompt("FP READY\r\n");
    }

    fp_console(now_ms);
    fp_check_timeouts(now_ms);
    fp_drain_rx(now_ms);
    fp_try_send(now_ms);
    fp_flush();
}
#endif /* M2_FINGER */
