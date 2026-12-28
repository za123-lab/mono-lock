/*
 * wifi_setup_store.h —— 手机配网网关配置的 AT24C02 A/B 双槽存储（纯 C，无 HAL/RTOS/动态分配）。
 *
 * 依据 docs/26 §3「保存什么」与 docs/07 §3 持久化要求：
 *   - STM32 只持久化：网关 IPv4、端口、network_configured 标记、格式版本、seq、CRC。
 *     路由器 WiFi 口令由 ESP Flash 保存（CWJAP_DEF），本模块不保存任何口令。
 *   - A/B 两槽各 32 字节：A=0x80..0x9F、B=0xA0..0xBF（避开 M1 写测 0x10..0x1F）。
 *   - 写流程：写非活动槽先置无效(flags=0) → 写整记录 → 读回校验 → 最后单字节提交有效标记。
 *     任一步失败：先前有效槽保持不变，返回错误（上层据此报“网关未保存”，不宣称整体回滚）。
 *   - load：A/B 取 CRC/魔数/版本/有效位均通过且 seq 最新者；seq 回绕安全比较。
 *
 * 分区未确认保护（fail-closed）：
 *   - docs/03 §5 尚未实测 24C02 可读写、全片分配未核实。confirmed=0 时本模块拒绝任何总线读写，
 *     load/save 直接返回 ERR_NOT_CONFIRMED；只有注入 confirmed=1（如主机假总线 / 实板核实后）才访问总线。
 *
 * 记录字节布局（32 B，小端；CRC 覆盖 [0..29]）：
 *   [0]   magic0 = 0x57 ('W')
 *   [1]   magic1 = 0x46 ('F')
 *   [2]   version = 1
 *   [3]   flags：bit0=有效提交位 VALID，bit1=network_configured
 *   [4..7]   seq (uint32 LE)
 *   [8..11]  ipv4 (a.b.c.d)
 *   [12..13] port (uint16 LE)
 *   [14]  network_configured (0/1，与 flags bit1 冗余，便于人读)
 *   [15]  保留 0
 *   [16..29] 保留 0
 *   [30..31] CRC16-CCITT (0x1021, init 0xFFFF) over 固定字段区 [4..29]，LE
 *           （不含 [0..3] 魔数/版本/提交标记，故最后单字节提交有效标记不改变 CRC）
 *
 * 【新增字段 / 命令扩展方法（批量添加）】
 *   本记录只持久化“网关 IPv4 + 端口 + network_configured + version/seq/CRC”，路由器 WiFi 口令
 *   一律不落 STM32（只存 ESP Flash 的 CWJAP_DEF）。如需新增持久化字段（例如网关主机名、
 *   SSID 指纹、备用端口、策略位），按以下步骤批量扩展、保持向后兼容：
 *     1) 在预留区 [15..29] 内分配新字段的固定偏移与长度，并在 encode_rec()/decode_rec()
 *        同步加入写入/读回（decode 侧对旧记录缺失字段给默认值）；
 *     2) 升级 version([2]) 并保留旧版本读取分支（旧记录 version != 新→按迁移或视为无效）；
 *     3) CRC 覆盖区间 [4..29] 保持不变则新字段自动纳入校验；若字段需越过 [29]，须同步调整
 *        WIFI_SETUP_SLOT_SIZE 与 CRC 区间，但 A 槽(0x80)/B 槽(0xA0)/提交位 [3] 语义不变；
 *     4) 配网页表单（wifi_setup_page.h 的 host/port/ssid/password/keepMode 控件）、
 *        wifi_setup_http.c 的字段解析（form_get("host"/"port"/…)）、wifi_setup.c 的
 *        pending_* 与 do_save_and_finish 提交参数，三处一并批量添加；并同步 docs/04 附录。
 */
#ifndef WIFI_SETUP_STORE_H
#define WIFI_SETUP_STORE_H

#include <stddef.h>
#include <stdint.h>
#include "at24c02.h"

#define WIFI_SETUP_SLOT_A_ADDR   0x80u
#define WIFI_SETUP_SLOT_B_ADDR   0xA0u
#define WIFI_SETUP_SLOT_SIZE     32u

#define WIFI_SETUP_REC_MAGIC0    0x57u
#define WIFI_SETUP_REC_MAGIC1    0x46u
#define WIFI_SETUP_REC_VERSION   1u
#define WIFI_SETUP_REC_FLAG_VALID  0x01u
#define WIFI_SETUP_REC_FLAG_NETCFG 0x02u

typedef enum
{
    WIFI_SETUP_STORE_OK = 0,
    WIFI_SETUP_STORE_ERR_ARG = -1,
    WIFI_SETUP_STORE_ERR_NOT_CONFIRMED = -2,  /* 分区未确认，拒绝任何总线访问 */
    WIFI_SETUP_STORE_ERR_EMPTY = -3,          /* 无有效记录 */
    WIFI_SETUP_STORE_ERR_IO = -4,             /* 总线读/写失败 */
    WIFI_SETUP_STORE_ERR_VERIFY = -5          /* 读回不一致 */
} wifi_setup_store_err_t;

typedef struct
{
    uint32_t seq;
    uint8_t  ipv4[4];
    uint16_t port;
    uint8_t  network_configured;   /* 0/1 */
} wifi_setup_cfg_rec_t;

typedef struct
{
    const at24c02_bus_t *bus;
    void                *ctx;
    uint8_t              confirmed;   /* 1=已确认分区可读写；0=fail-closed */
} wifi_setup_store_t;

/* CRC16-CCITT(0x1021, init 0xFFFF)。用于记录完整性校验；亦公开供主机测试构造记录。 */
uint16_t wifi_setup_store_crc16(const uint8_t *data, size_t len);

/*
 * 初始化。confirmed=1 才允许访问总线；confirmed=0 时 load/save 一律 ERR_NOT_CONFIRMED。
 * bus/ctx 即使 confirmed=0 也需传入（后续可 set_confirmed 启用）。
 */
int wifi_setup_store_init(wifi_setup_store_t *st, const at24c02_bus_t *bus, void *ctx, uint8_t confirmed);

/* 运行期开启/关闭分区确认（例如实板核实 24C02 后置 1）。 */
void wifi_setup_store_set_confirmed(wifi_setup_store_t *st, uint8_t confirmed);

/* 载入最新有效记录到 out；无有效记录 ERR_EMPTY；未确认 ERR_NOT_CONFIRMED。 */
int wifi_setup_store_load(wifi_setup_store_t *st, wifi_setup_cfg_rec_t *out);

/*
 * 保存一条新记录：内部自动 seq=旧最新+1（无旧记录则为 1），写入非活动槽。
 * ipv4 必须为 4 字节；port 1..65535；network_configured 归一为 0/1。
 * 成功后 *out_seq（可为 NULL）回填实际 seq。失败时先前有效槽保持不变。
 */
int wifi_setup_store_save(wifi_setup_store_t *st, const uint8_t ipv4[4], uint16_t port,
                          uint8_t network_configured, uint32_t *out_seq);

#endif /* WIFI_SETUP_STORE_H */
