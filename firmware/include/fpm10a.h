/*
 * FPM10A 指纹模块通信协议核（纯 C，无 HAL/RTOS 依赖）。
 *
 * 依据：项目 [docs/17 P2 指纹 FPM10A](../docs/17-下一步开发计划.md) 与
 * docs/19 §B（UART2 / PA2+PA3 / 57600 8N1 为旧报告候选值，模块真实手册与线序待 H1 核实）。
 *
 * 帧格式（模块手册通用定义）：
 *   EF 01 | ADDR(4, 大端, 默认 FF FF FF FF) | PID(1) | LEN(2, 大端) | CONTENT(N) | SUM(2, 大端)
 *   LEN = N + 2（内容长度 + 2 字节校验和），整帧长度 = 6 + 1 + 2 + N + 2 = 11 + N = 9 + LEN。
 *   SUM = PID + LEN_H + LEN_L + CONTENT 各字节累加，取低 16 位。
 *   PID：0x01 命令包、0x07 应答包（ACK）、0x02 数据包。
 *   CONTENT[0] 在应答包中为确认码（0x00 成功）。
 *
 * 本模块只做「组帧 / 分段收包 / 校验 / 字段解析」，不访问硬件、不管理超时：
 *   - 组帧失败返回负的 fpm10a_err_t；成功返回帧字节数。
 *   - 流式解析器 fpm10a_parser_feed() 逐字节喂入，自动丢弃帧头前垃圾、拒绝超长/校验错；
 *     返回 FPM10A_FEED_FRAME 时通过访问函数读取当前帧，下一次 feed 会自动清空进入下一帧。
 *   - 响应解析函数在确认码 != 0 时仍返回 0（解析格式成功），由调用方检查 *ack 判定模块拒绝。
 *
 * 确认码名称表仅覆盖通用手册 0x00～0x0A；更高确认码返回 "UNKNOWN"，诊断行同时打印原始十六进制码。
 * 模块真实型号/固件与完整确认码表以 H1 核实后的实物手册为准。
 */
#ifndef FPM10A_H
#define FPM10A_H

#include <stdint.h>
#include <stddef.h>

#define FPM10A_HEADER0        0xEFu
#define FPM10A_HEADER1        0x01u
#define FPM10A_DEFAULT_ADDRESS 0xFFFFFFFFUL

/* 包标识（PID）。 */
#define FPM10A_PID_COMMAND    0x01u
#define FPM10A_PID_DATA       0x02u
#define FPM10A_PID_ACK        0x07u

/* 指令码。 */
#define FPM10A_CMD_GEN_IMG        0x01u /* 采集指纹图像 */
#define FPM10A_CMD_IMG2TZ         0x02u /* 生成特征并存入 CharBuffer */
#define FPM10A_CMD_MATCH          0x03u /* 比对两个 CharBuffer */
#define FPM10A_CMD_SEARCH         0x04u /* 在指纹库中搜索 */
#define FPM10A_CMD_REG_MODEL      0x05u /* 合并两个特征为模板 */
#define FPM10A_CMD_STORE          0x06u /* 保存模板到页 */
#define FPM10A_CMD_LOAD_CHAR      0x07u /* 从页加载模板到 CharBuffer */
#define FPM10A_CMD_DELETE         0x0Cu /* 删除指定页/范围 */
#define FPM10A_CMD_EMPTY          0x0Du /* 清空指纹库 */
#define FPM10A_CMD_READ_SYS_PARA  0x0Fu /* 读取系统参数 */
#define FPM10A_CMD_VERIFY_PWD     0x13u /* 校验口令 */
#define FPM10A_CMD_READ_CON_LIST  0x1Fu /* 读取指纹库索引表 */
#define FPM10A_CMD_CANCEL         0x30u /* 取消当前指令 */

/* 模块状态/范围常量（协议 v6 约定 page 0～999）。 */
#define FPM10A_BUFFER_ID_MIN      1u
#define FPM10A_BUFFER_ID_MAX      2u
#define FPM10A_PAGE_MAX           999u
#define FPM10A_PAGE_COUNT_MAX     1000u
#define FPM10A_PWD_LEN            4u

/* 应答确认码（通用手册 0x00～0x0A）。 */
#define FPM10A_ACK_OK             0x00u
#define FPM10A_ACK_RX_ERROR       0x01u /* 数据包接收错误 */
#define FPM10A_ACK_NO_FINGER      0x02u /* 传感器上没有手指 */
#define FPM10A_ACK_IMG_FAIL       0x03u /* 采集指纹图像失败 */
#define FPM10A_ACK_IMG_DRY        0x04u /* 图像太干/太淡 */
#define FPM10A_ACK_IMG_WET        0x05u /* 图像太湿/太糊 */
#define FPM10A_ACK_IMG_MESSY      0x06u /* 图像太乱 */
#define FPM10A_ACK_FEW_FEATURES   0x07u /* 特征点太少 */
#define FPM10A_ACK_MISMATCH       0x08u /* 指纹不一致 */
#define FPM10A_ACK_NOT_FOUND      0x09u /* 搜索不到 */
#define FPM10A_ACK_MERGE_FAIL     0x0Au /* 特征合并失败 */

/* 保留通用收包上限；0x1F 每次只返回一页。 */
#define FPM10A_INDEX_BYTES        32u
#define FPM10A_INDEX_SLOTS        (8u * FPM10A_INDEX_BYTES)
#define FPM10A_INDEX_ACK_LEN      (1u + FPM10A_INDEX_BYTES)
#define FPM10A_MAX_CONTENT        1024u
#define FPM10A_MAX_FRAME          (11u + FPM10A_MAX_CONTENT) /* 1035 */
#define FPM10A_MAX_PARAM          16u

/* 通用返回码。 */
typedef enum
{
    FPM10A_OK = 0,
    FPM10A_ERR_ARG = -1,    /* 空指针或参数非法 */
    FPM10A_ERR_SHORT = -2,  /* 输入/响应长度不足 */
    FPM10A_ERR_CAP = -3,    /* 输出缓冲容量不足 */
    FPM10A_ERR_RANGE = -4,  /* 页号/缓冲区号等超出协议范围 */
    FPM10A_ERR_FORMAT = -5  /* 响应内容格式不一致（如数量大于索引表长度） */
} fpm10a_err_t;

/* ---------------- 组帧 ---------------- */

/* 通用组帧：pid+address+content 组装完整帧，成功返回总字节数（11+content_len），失败返回负值。 */
int fpm10a_build_frame(uint8_t pid, uint32_t address, const uint8_t *content,
                       uint16_t content_len, uint8_t *out, size_t cap);

/* 命令帧：CONTENT = [cmd, params...]，默认地址 0xFFFFFFFF，PID=0x01。成功返回帧长。 */
int fpm10a_build_command(uint8_t cmd, const uint8_t *params, uint16_t param_len,
                         uint8_t *out, size_t cap);

/* 常用命令快捷组帧（参数先校验范围；成功返回帧长，失败返回负的 fpm10a_err_t）。 */
int fpm10a_cmd_gen_img(uint8_t *out, size_t cap);
int fpm10a_cmd_img2tz(uint8_t buffer_id, uint8_t *out, size_t cap);
int fpm10a_cmd_match(uint8_t *out, size_t cap);
int fpm10a_cmd_search(uint8_t buffer_id, uint16_t start_page, uint16_t page_count,
                      uint8_t *out, size_t cap);
int fpm10a_cmd_reg_model(uint8_t *out, size_t cap);
int fpm10a_cmd_store(uint8_t buffer_id, uint16_t page_id, uint8_t *out, size_t cap);
int fpm10a_cmd_load_char(uint8_t buffer_id, uint16_t page_id, uint8_t *out, size_t cap);
int fpm10a_cmd_delete(uint16_t page_id, uint16_t count, uint8_t *out, size_t cap);
int fpm10a_cmd_empty(uint8_t *out, size_t cap);
int fpm10a_cmd_read_sys_para(uint8_t *out, size_t cap);
int fpm10a_cmd_read_con_list(uint8_t index_page, uint8_t *out, size_t cap);
int fpm10a_cmd_verify_pwd(uint32_t password, uint8_t *out, size_t cap);
int fpm10a_cmd_cancel(uint8_t *out, size_t cap);

/* ---------------- 流式收包解析 ---------------- */

typedef enum
{
    FPM10A_FEED_WAIT = 0,         /* 已吸收该字节，帧未完成（或垃圾字节已丢弃） */
    FPM10A_FEED_FRAME = 1,        /* 收到完整且校验通过的帧，可用访问函数读取 */
    FPM10A_FEED_BAD_LENGTH = -1,  /* 长度域非法（<3 或内容超过 FPM10A_MAX_CONTENT） */
    FPM10A_FEED_BAD_CHECKSUM = -2 /* 校验和错误，已丢弃候选帧重新找帧头 */
} fpm10a_feed_t;

typedef struct
{
    uint8_t  buf[FPM10A_MAX_FRAME]; /* 当前候选帧/已完成帧 */
    uint16_t len;                   /* 已收字节数 */
    uint16_t total;                 /* 帧头与长度域确定后的整帧长度，0=未确定 */
    uint8_t  frame_ready;           /* 1=buf 中为完整有效帧；下一次 feed 先清空 */
    uint32_t frames_ok;             /* 校验通过的帧数 */
    uint32_t bad_checksum;          /* 校验出错次数 */
    uint32_t bad_length;            /* 长度非法次数 */
    uint32_t dropped_bytes;         /* 帧头前被丢弃的垃圾字节数 */
} fpm10a_parser_t;

void fpm10a_parser_init(fpm10a_parser_t *p);
/* 仅清空当前候选帧/完成标志，保留统计计数；用于超时后丢弃半帧再发新命令。 */
void fpm10a_parser_reset(fpm10a_parser_t *p);

/* 逐字节喂入。p 为 NULL 时安全返回 FPM10A_FEED_WAIT。 */
fpm10a_feed_t fpm10a_parser_feed(fpm10a_parser_t *p, uint8_t byte);

/* 读取最近一次 FPM10A_FEED_FRAME 帧；无有效帧时返回 0 / NULL / 0。 */
uint8_t        fpm10a_parser_pid(const fpm10a_parser_t *p);
uint32_t       fpm10a_parser_address(const fpm10a_parser_t *p);
const uint8_t *fpm10a_parser_content(const fpm10a_parser_t *p);
uint16_t       fpm10a_parser_content_len(const fpm10a_parser_t *p);
const uint8_t *fpm10a_parser_frame(const fpm10a_parser_t *p);
uint16_t       fpm10a_parser_frame_len(const fpm10a_parser_t *p);

/* ---------------- 应答内容解析 ---------------- */

/* 读系统参数（ReadSysPara）16 字节布局：状态(2) 系统号(2) 容量(2) 安全等级(2)
 * 设备地址(4) 包大小(2) 波特率设置(2)。 */
typedef struct
{
    uint16_t status;
    uint16_t system_id;
    uint16_t capacity;
    uint16_t security_level;
    uint32_t device_address;
    uint16_t packet_size;
    uint16_t baud_setting;
} fpm10a_sys_para_t;

/* 解析确认码：content 至少 1 字节。 */
int fpm10a_parse_ack(const uint8_t *content, uint16_t content_len, uint8_t *ack);

/* 解析 Search 应答：ack=0 时至少 5 字节 [00, page(2), score(2)]；失败时 page/score 置 0。 */
int fpm10a_parse_search(const uint8_t *content, uint16_t content_len,
                        uint8_t *ack, uint16_t *page_id, uint16_t *score);

/* 解析 Match 应答：ack=0 时至少 3 字节 [00, score(2)]；失败时 score 置 0。 */
int fpm10a_parse_match(const uint8_t *content, uint16_t content_len,
                       uint8_t *ack, uint16_t *score);

/* 解析 ReadSysPara 应答：ack=0 时至少 17 字节；失败时 para 清零。 */
int fpm10a_parse_sys_para(const uint8_t *content, uint16_t content_len,
                          uint8_t *ack, fpm10a_sys_para_t *para);

/* 每轮从零初始化。按页追加，covered 等于可信容量后才可使用 table。 */
typedef struct
{
    uint16_t covered;
    uint16_t count;
    uint8_t table[FPM10A_PAGE_COUNT_MAX];
} fpm10a_index_t;

/* 仅处理成功 ACK。页号由在途请求提供，模块不回显。 */
int fpm10a_index_append(fpm10a_index_t *index, uint16_t capacity, uint8_t index_page,
                        const uint8_t *content, uint16_t content_len);

/* 索引表辅助：table 每字节 1 表示该页已存模板，0 表示空页。 */
uint16_t fpm10a_con_list_used(const uint8_t *table, uint16_t table_len);
int      fpm10a_con_list_page_used(const uint8_t *table, uint16_t table_len, uint16_t page);
/* 返回大于 after_page 的最小已用页；无则返回 0xFFFF。 */
uint16_t fpm10a_con_list_next_page(const uint8_t *table, uint16_t table_len, uint16_t after_page);

/* 索引表覆盖校验结果（F05 单一校验入口，失败时调用方必须视为「索引未知」）。 */
typedef enum
{
    FPM10A_INDEX_OK = 0,
    FPM10A_INDEX_ERR_ARG = -1,      /* 输出指针为空 */
    FPM10A_INDEX_ERR_TABLE = -2,    /* table 为空（缺表/短包已被解析器拦截，此为二次防御） */
    FPM10A_INDEX_ERR_CAP = -3,      /* 可信容量不在 1..1000（无有效 ReadSysPara 时禁止校验通过） */
    FPM10A_INDEX_ERR_LEN = -4,      /* 表长 != 可信容量（短表/长表/表长 0） */
    FPM10A_INDEX_ERR_COUNT = -5,    /* count > 容量 */
    FPM10A_INDEX_ERR_VALUE = -6,    /* 表项出现非 0/1 的未定义值 */
    FPM10A_INDEX_ERR_MISMATCH = -7  /* 统计 occupied != count */
} fpm10a_index_err_t;

/*
 * 用「可信容量」校验一次 ReadConList 结果（纯 C，供 app 层写前/写后核对统一调用）：
 *   - capacity 必须由本次有效 ReadSysPara 得来，且 1..1000；
 *   - table 非空，table_len 必须等于 capacity（不把任意页长度当总容量）；
 *   - count <= capacity；
 *   - 每个表项只能是已定义的空闲(0)或占用(1)，统计 occupied 必须等于 count；
 *   - 成功返回 FPM10A_INDEX_OK 并写 *occupied_out（可为 NULL）。
 * 任一条件失败返回对应负值，调用方不得据此放宽容量或确认「空闲/清空成功」。
 */
int fpm10a_validate_index(const uint8_t *table, uint16_t table_len, uint16_t count,
                          uint16_t capacity, uint16_t *occupied_out);

/* 确认码名称（通用手册 0x00～0x0A；其余返回 "UNKNOWN"）。 */
const char *fpm10a_ack_name(uint8_t ack);

#endif /* FPM10A_H */
