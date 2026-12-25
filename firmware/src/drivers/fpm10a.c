/*
 * FPM10A 指纹模块协议核实现（纯 C）。语义与帧格式见 fpm10a.h。
 *
 * 设计取舍：
 *   - 组帧与解析不依赖 HAL/RTOS，主机 gcc 可直接测试；目标板由 m2_finger 组合 BSP 超时。
 *   - 解析器按字节流工作：帧头前垃圾自动丢弃并计数；长度域先校验上限，避免恶意/错位长度
 *     导致缓冲区溢出；校验失败只丢当前候选帧并从下一字节重新找 EF 01，能从不完整/错误帧恢复。
 *   - 一帧有效后保留在 buf 中供调用方读取；下一次 feed 自动开始下一帧。
 */
#include "fpm10a.h"

static uint16_t fpm_rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t fpm_rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void fpm_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void fpm_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static int fpm_buffer_id_valid(uint8_t buffer_id)
{
    return (buffer_id >= FPM10A_BUFFER_ID_MIN) && (buffer_id <= FPM10A_BUFFER_ID_MAX);
}

/* ---------------- 组帧 ---------------- */

int fpm10a_build_frame(uint8_t pid, uint32_t address, const uint8_t *content,
                       uint16_t content_len, uint8_t *out, size_t cap)
{
    uint16_t length_field;
    uint32_t sum;
    uint16_t i;
    uint16_t total;

    if ((out == NULL) || (content == NULL))
    {
        return (int)FPM10A_ERR_ARG;
    }
    if ((content_len == 0u) || (content_len > FPM10A_MAX_CONTENT))
    {
        return (int)FPM10A_ERR_RANGE;
    }
    /* 整帧 = 9 字节头/长度 + 内容 + 2 字节校验和 = 11 + content_len。 */
    total = (uint16_t)(11u + content_len);
    if (cap < (size_t)total)
    {
        return (int)FPM10A_ERR_CAP;
    }

    out[0] = FPM10A_HEADER0;
    out[1] = FPM10A_HEADER1;
    fpm_wr32(&out[2], address);
    out[6] = pid;
    length_field = (uint16_t)(content_len + 2u);
    fpm_wr16(&out[7], length_field);
    for (i = 0u; i < content_len; i++)
    {
        out[9u + i] = content[i];
    }

    sum = (uint32_t)pid + (uint32_t)out[7] + (uint32_t)out[8];
    for (i = 0u; i < content_len; i++)
    {
        sum += (uint32_t)content[i];
    }
    fpm_wr16(&out[9u + content_len], (uint16_t)(sum & 0xFFFFu));
    return (int)total;
}

int fpm10a_build_command(uint8_t cmd, const uint8_t *params, uint16_t param_len,
                         uint8_t *out, size_t cap)
{
    uint8_t content[1u + FPM10A_MAX_PARAM];
    uint16_t i;

    if (param_len > FPM10A_MAX_PARAM)
    {
        return (int)FPM10A_ERR_RANGE;
    }
    if ((param_len > 0u) && (params == NULL))
    {
        return (int)FPM10A_ERR_ARG;
    }
    content[0] = cmd;
    for (i = 0u; i < param_len; i++)
    {
        content[1u + i] = params[i];
    }
    return fpm10a_build_frame(FPM10A_PID_COMMAND, (uint32_t)FPM10A_DEFAULT_ADDRESS,
                              content, (uint16_t)(1u + param_len), out, cap);
}

int fpm10a_cmd_gen_img(uint8_t *out, size_t cap)
{
    return fpm10a_build_command((uint8_t)FPM10A_CMD_GEN_IMG, NULL, 0u, out, cap);
}

int fpm10a_cmd_img2tz(uint8_t buffer_id, uint8_t *out, size_t cap)
{
    uint8_t param[1];

    if (fpm_buffer_id_valid(buffer_id) == 0)
    {
        return (int)FPM10A_ERR_RANGE;
    }
    param[0] = buffer_id;
    return fpm10a_build_command((uint8_t)FPM10A_CMD_IMG2TZ, param, 1u, out, cap);
}

int fpm10a_cmd_match(uint8_t *out, size_t cap)
{
    return fpm10a_build_command((uint8_t)FPM10A_CMD_MATCH, NULL, 0u, out, cap);
}

int fpm10a_cmd_search(uint8_t buffer_id, uint16_t start_page, uint16_t page_count,
                      uint8_t *out, size_t cap)
{
    uint8_t param[5];

    if (fpm_buffer_id_valid(buffer_id) == 0)
    {
        return (int)FPM10A_ERR_RANGE;
    }
    if ((page_count == 0u) || (page_count > FPM10A_PAGE_COUNT_MAX) ||
        (start_page > FPM10A_PAGE_MAX) ||
        ((uint32_t)start_page + (uint32_t)page_count > (uint32_t)FPM10A_PAGE_COUNT_MAX))
    {
        return (int)FPM10A_ERR_RANGE;
    }
    param[0] = buffer_id;
    fpm_wr16(&param[1], start_page);
    fpm_wr16(&param[3], page_count);
    return fpm10a_build_command((uint8_t)FPM10A_CMD_SEARCH, param, 5u, out, cap);
}

int fpm10a_cmd_reg_model(uint8_t *out, size_t cap)
{
    return fpm10a_build_command((uint8_t)FPM10A_CMD_REG_MODEL, NULL, 0u, out, cap);
}

int fpm10a_cmd_store(uint8_t buffer_id, uint16_t page_id, uint8_t *out, size_t cap)
{
    uint8_t param[3];

    if ((fpm_buffer_id_valid(buffer_id) == 0) || (page_id > FPM10A_PAGE_MAX))
    {
        return (int)FPM10A_ERR_RANGE;
    }
    param[0] = buffer_id;
    fpm_wr16(&param[1], page_id);
    return fpm10a_build_command((uint8_t)FPM10A_CMD_STORE, param, 3u, out, cap);
}

int fpm10a_cmd_load_char(uint8_t buffer_id, uint16_t page_id, uint8_t *out, size_t cap)
{
    uint8_t param[3];

    if ((fpm_buffer_id_valid(buffer_id) == 0) || (page_id > FPM10A_PAGE_MAX))
    {
        return (int)FPM10A_ERR_RANGE;
    }
    param[0] = buffer_id;
    fpm_wr16(&param[1], page_id);
    return fpm10a_build_command((uint8_t)FPM10A_CMD_LOAD_CHAR, param, 3u, out, cap);
}

int fpm10a_cmd_delete(uint16_t page_id, uint16_t count, uint8_t *out, size_t cap)
{
    uint8_t param[4];

    if ((page_id > FPM10A_PAGE_MAX) || (count == 0u) ||
        (count > FPM10A_PAGE_COUNT_MAX) ||
        ((uint32_t)page_id + (uint32_t)count > (uint32_t)FPM10A_PAGE_COUNT_MAX))
    {
        return (int)FPM10A_ERR_RANGE;
    }
    fpm_wr16(&param[0], page_id);
    fpm_wr16(&param[2], count);
    return fpm10a_build_command((uint8_t)FPM10A_CMD_DELETE, param, 4u, out, cap);
}

int fpm10a_cmd_empty(uint8_t *out, size_t cap)
{
    return fpm10a_build_command((uint8_t)FPM10A_CMD_EMPTY, NULL, 0u, out, cap);
}

int fpm10a_cmd_read_sys_para(uint8_t *out, size_t cap)
{
    return fpm10a_build_command((uint8_t)FPM10A_CMD_READ_SYS_PARA, NULL, 0u, out, cap);
}

int fpm10a_cmd_read_con_list(uint8_t index_page, uint8_t *out, size_t cap)
{
    if ((uint32_t)index_page * FPM10A_INDEX_SLOTS >= FPM10A_PAGE_COUNT_MAX)
    {
        return (int)FPM10A_ERR_RANGE;
    }
    return fpm10a_build_command((uint8_t)FPM10A_CMD_READ_CON_LIST, &index_page, 1u, out, cap);
}

int fpm10a_cmd_verify_pwd(uint32_t password, uint8_t *out, size_t cap)
{
    uint8_t param[FPM10A_PWD_LEN];

    fpm_wr32(param, password);
    return fpm10a_build_command((uint8_t)FPM10A_CMD_VERIFY_PWD, param, FPM10A_PWD_LEN,
                                out, cap);
}

int fpm10a_cmd_cancel(uint8_t *out, size_t cap)
{
    return fpm10a_build_command((uint8_t)FPM10A_CMD_CANCEL, NULL, 0u, out, cap);
}

/* ---------------- 流式收包解析 ---------------- */

void fpm10a_parser_reset(fpm10a_parser_t *p)
{
    if (p == NULL)
    {
        return;
    }
    p->len = 0u;
    p->total = 0u;
    p->frame_ready = 0u;
}

void fpm10a_parser_init(fpm10a_parser_t *p)
{
    uint16_t i;

    if (p == NULL)
    {
        return;
    }
    for (i = 0u; i < (uint16_t)FPM10A_MAX_FRAME; i++)
    {
        p->buf[i] = 0u;
    }
    p->len = 0u;
    p->total = 0u;
    p->frame_ready = 0u;
    p->frames_ok = 0u;
    p->bad_checksum = 0u;
    p->bad_length = 0u;
    p->dropped_bytes = 0u;
}

fpm10a_feed_t fpm10a_parser_feed(fpm10a_parser_t *p, uint8_t byte)
{
    if (p == NULL)
    {
        return FPM10A_FEED_WAIT;
    }

    /* 上一帧读取完毕后，收到新字节时开始下一帧。 */
    if (p->frame_ready != 0u)
    {
        p->len = 0u;
        p->total = 0u;
        p->frame_ready = 0u;
    }

    if (p->len == 0u)
    {
        if (byte != (uint8_t)FPM10A_HEADER0)
        {
            p->dropped_bytes++;
            return FPM10A_FEED_WAIT;
        }
        p->buf[0] = byte;
        p->len = 1u;
        return FPM10A_FEED_WAIT;
    }

    if (p->len == 1u)
    {
        if (byte == (uint8_t)FPM10A_HEADER1)
        {
            p->buf[1] = byte;
            p->len = 2u;
            return FPM10A_FEED_WAIT;
        }
        if (byte == (uint8_t)FPM10A_HEADER0)
        {
            /* 连续 0xEF：把当前字节当作新的第一个帧头字节，旧的 0xEF 记为丢弃。 */
            p->dropped_bytes++;
            return FPM10A_FEED_WAIT;
        }
        /* 0xEF 后不是 0x01：两个字节都不是有效帧头起点。 */
        p->dropped_bytes += 2u;
        p->len = 0u;
        return FPM10A_FEED_WAIT;
    }

    if (p->total == 0u)
    {
        uint16_t length_field;

        p->buf[p->len] = byte;
        p->len++;
        if (p->len < 9u)
        {
            return FPM10A_FEED_WAIT;
        }
        length_field = fpm_rd16(&p->buf[7]);
        /* LEN = 内容长度 + 2；内容至少 1 字节（确认码/命令码），至多 FPM10A_MAX_CONTENT。 */
        if ((length_field < 3u) ||
            ((uint32_t)length_field - 2u > (uint32_t)FPM10A_MAX_CONTENT))
        {
            p->bad_length++;
            p->len = 0u;
            return FPM10A_FEED_BAD_LENGTH;
        }
        p->total = (uint16_t)(9u + length_field);
        return FPM10A_FEED_WAIT;
    }

    if (p->len < p->total)
    {
        p->buf[p->len] = byte;
        p->len++;
        if (p->len == p->total)
        {
            uint32_t sum = 0u;
            uint16_t got;
            uint16_t i;

            for (i = 6u; i < (uint16_t)(p->total - 2u); i++)
            {
                sum += (uint32_t)p->buf[i];
            }
            got = fpm_rd16(&p->buf[p->total - 2u]);
            if ((uint16_t)(sum & 0xFFFFu) != got)
            {
                p->bad_checksum++;
                p->len = 0u;
                p->total = 0u;
                return FPM10A_FEED_BAD_CHECKSUM;
            }
            p->frames_ok++;
            p->frame_ready = 1u;
            return FPM10A_FEED_FRAME;
        }
        return FPM10A_FEED_WAIT;
    }

    /* 理论不可达：len 不会超过 total。保守复位重新同步。 */
    p->len = 0u;
    p->total = 0u;
    return FPM10A_FEED_BAD_LENGTH;
}

uint8_t fpm10a_parser_pid(const fpm10a_parser_t *p)
{
    if ((p == NULL) || (p->frame_ready == 0u))
    {
        return 0u;
    }
    return p->buf[6];
}

uint32_t fpm10a_parser_address(const fpm10a_parser_t *p)
{
    if ((p == NULL) || (p->frame_ready == 0u))
    {
        return 0u;
    }
    return fpm_rd32(&p->buf[2]);
}

const uint8_t *fpm10a_parser_content(const fpm10a_parser_t *p)
{
    if ((p == NULL) || (p->frame_ready == 0u))
    {
        return NULL;
    }
    return &p->buf[9];
}

uint16_t fpm10a_parser_content_len(const fpm10a_parser_t *p)
{
    if ((p == NULL) || (p->frame_ready == 0u) || (p->total < 11u))
    {
        return 0u;
    }
    return (uint16_t)(p->total - 11u);
}

const uint8_t *fpm10a_parser_frame(const fpm10a_parser_t *p)
{
    if ((p == NULL) || (p->frame_ready == 0u))
    {
        return NULL;
    }
    return p->buf;
}

uint16_t fpm10a_parser_frame_len(const fpm10a_parser_t *p)
{
    if ((p == NULL) || (p->frame_ready == 0u))
    {
        return 0u;
    }
    return p->total;
}

/* ---------------- 应答内容解析 ---------------- */

int fpm10a_parse_ack(const uint8_t *content, uint16_t content_len, uint8_t *ack)
{
    if ((content == NULL) || (ack == NULL))
    {
        return (int)FPM10A_ERR_ARG;
    }
    if (content_len < 1u)
    {
        return (int)FPM10A_ERR_SHORT;
    }
    *ack = content[0];
    return (int)FPM10A_OK;
}

int fpm10a_parse_search(const uint8_t *content, uint16_t content_len,
                        uint8_t *ack, uint16_t *page_id, uint16_t *score)
{
    if ((content == NULL) || (ack == NULL) || (page_id == NULL) || (score == NULL))
    {
        return (int)FPM10A_ERR_ARG;
    }
    if (content_len < 1u)
    {
        return (int)FPM10A_ERR_SHORT;
    }
    *page_id = 0u;
    *score = 0u;
    *ack = content[0];
    if (*ack != (uint8_t)FPM10A_ACK_OK)
    {
        return (int)FPM10A_OK;
    }
    if (content_len < 5u)
    {
        return (int)FPM10A_ERR_SHORT;
    }
    *page_id = fpm_rd16(&content[1]);
    *score = fpm_rd16(&content[3]);
    return (int)FPM10A_OK;
}

int fpm10a_parse_match(const uint8_t *content, uint16_t content_len,
                       uint8_t *ack, uint16_t *score)
{
    if ((content == NULL) || (ack == NULL) || (score == NULL))
    {
        return (int)FPM10A_ERR_ARG;
    }
    if (content_len < 1u)
    {
        return (int)FPM10A_ERR_SHORT;
    }
    *score = 0u;
    *ack = content[0];
    if (*ack != (uint8_t)FPM10A_ACK_OK)
    {
        return (int)FPM10A_OK;
    }
    if (content_len < 3u)
    {
        return (int)FPM10A_ERR_SHORT;
    }
    *score = fpm_rd16(&content[1]);
    return (int)FPM10A_OK;
}

int fpm10a_parse_sys_para(const uint8_t *content, uint16_t content_len,
                          uint8_t *ack, fpm10a_sys_para_t *para)
{
    if ((content == NULL) || (ack == NULL) || (para == NULL))
    {
        return (int)FPM10A_ERR_ARG;
    }
    para->status = 0u;
    para->system_id = 0u;
    para->capacity = 0u;
    para->security_level = 0u;
    para->device_address = 0u;
    para->packet_size = 0u;
    para->baud_setting = 0u;
    if (content_len < 1u)
    {
        return (int)FPM10A_ERR_SHORT;
    }
    *ack = content[0];
    if (*ack != (uint8_t)FPM10A_ACK_OK)
    {
        return (int)FPM10A_OK;
    }
    if (content_len < 17u)
    {
        return (int)FPM10A_ERR_SHORT;
    }
    para->status = fpm_rd16(&content[1]);
    para->system_id = fpm_rd16(&content[3]);
    para->capacity = fpm_rd16(&content[5]);
    para->security_level = fpm_rd16(&content[7]);
    para->device_address = fpm_rd32(&content[9]);
    para->packet_size = fpm_rd16(&content[13]);
    para->baud_setting = fpm_rd16(&content[15]);
    return (int)FPM10A_OK;
}

int fpm10a_index_append(fpm10a_index_t *index, uint16_t capacity, uint8_t index_page,
                        const uint8_t *content, uint16_t content_len)
{
    uint32_t base = (uint32_t)index_page * FPM10A_INDEX_SLOTS;
    uint16_t i;
    uint8_t used;

    if ((index == NULL) || (content == NULL))
    {
        return (int)FPM10A_ERR_ARG;
    }
    if ((capacity > FPM10A_PAGE_COUNT_MAX) || (base >= capacity) ||
        (base != index->covered))
    {
        return (int)FPM10A_ERR_RANGE;
    }
    if (content_len < FPM10A_INDEX_ACK_LEN)
    {
        return (int)FPM10A_ERR_SHORT;
    }
    if ((content_len != FPM10A_INDEX_ACK_LEN) || (content[0] != FPM10A_ACK_OK))
    {
        return (int)FPM10A_ERR_FORMAT;
    }
    /* 低位优先。末页只取实际容量以内的位，不把填充位算成模板。 */
    for (i = 0u; (i < FPM10A_INDEX_SLOTS) && (base + i < capacity); i++)
    {
        used = (uint8_t)((content[1u + i / 8u] >> (i % 8u)) & 1u);
        index->table[base + i] = used;
        index->count += used;
        index->covered++;
    }
    return (int)FPM10A_OK;
}

uint16_t fpm10a_con_list_used(const uint8_t *table, uint16_t table_len)
{
    uint16_t i;
    uint16_t used = 0u;

    if (table == NULL)
    {
        return 0u;
    }
    for (i = 0u; i < table_len; i++)
    {
        if (table[i] == 1u)
        {
            used++;
        }
    }
    return used;
}

int fpm10a_con_list_page_used(const uint8_t *table, uint16_t table_len, uint16_t page)
{
    if ((table == NULL) || (page >= table_len))
    {
        return -1;
    }
    return (table[page] == 1u) ? 1 : 0;
}

uint16_t fpm10a_con_list_next_page(const uint8_t *table, uint16_t table_len, uint16_t after_page)
{
    uint32_t i;

    if (table == NULL)
    {
        return 0xFFFFu;
    }
    for (i = (uint32_t)after_page + 1u; i < (uint32_t)table_len; i++)
    {
        if (table[i] == 1u)
        {
            return (uint16_t)i;
        }
    }
    return 0xFFFFu;
}

int fpm10a_validate_index(const uint8_t *table, uint16_t table_len, uint16_t count,
                          uint16_t capacity, uint16_t *occupied_out)
{
    uint16_t i;
    uint16_t occupied = 0u;

    if (occupied_out != NULL)
    {
        *occupied_out = 0u;
    }
    /* 可信容量：仅接受本次有效 ReadSysPara 得到的 1..1000。 */
    if ((capacity == 0u) || (capacity > (uint16_t)FPM10A_PAGE_COUNT_MAX))
    {
        return (int)FPM10A_INDEX_ERR_CAP;
    }
    if (table == NULL)
    {
        return (int)FPM10A_INDEX_ERR_TABLE;
    }
    /* 表长必须等于可信容量，短表/长表/表长 0 一律拒绝，不把任意页长度当总容量。 */
    if (table_len != capacity)
    {
        return (int)FPM10A_INDEX_ERR_LEN;
    }
    if (count > capacity)
    {
        return (int)FPM10A_INDEX_ERR_COUNT;
    }
    for (i = 0u; i < table_len; i++)
    {
        if (table[i] == 0u)
        {
            continue;
        }
        if (table[i] == 1u)
        {
            occupied++;
            continue;
        }
        /* 未定义值（如 2/0xFF）不得被当作空闲或占用。 */
        return (int)FPM10A_INDEX_ERR_VALUE;
    }
    if (occupied != count)
    {
        return (int)FPM10A_INDEX_ERR_MISMATCH;
    }
    if (occupied_out != NULL)
    {
        *occupied_out = occupied;
    }
    return (int)FPM10A_INDEX_OK;
}

const char *fpm10a_ack_name(uint8_t ack)
{
    switch (ack)
    {
    case FPM10A_ACK_OK:
        return "OK";
    case FPM10A_ACK_RX_ERROR:
        return "RX_ERR";
    case FPM10A_ACK_NO_FINGER:
        return "NO_FINGER";
    case FPM10A_ACK_IMG_FAIL:
        return "IMG_FAIL";
    case FPM10A_ACK_IMG_DRY:
        return "IMG_DRY";
    case FPM10A_ACK_IMG_WET:
        return "IMG_WET";
    case FPM10A_ACK_IMG_MESSY:
        return "IMG_MESSY";
    case FPM10A_ACK_FEW_FEATURES:
        return "FEW_FEATURES";
    case FPM10A_ACK_MISMATCH:
        return "MISMATCH";
    case FPM10A_ACK_NOT_FOUND:
        return "NOT_FOUND";
    case FPM10A_ACK_MERGE_FAIL:
        return "MERGE_FAIL";
    default:
        return "UNKNOWN";
    }
}
