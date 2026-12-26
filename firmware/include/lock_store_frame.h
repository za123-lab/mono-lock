#ifndef LOCK_STORE_FRAME_H
#define LOCK_STORE_FRAME_H

#include <stdint.h>
#include "lock_access.h"

/*
 * lock_store_frame — 人员凭据快照的「存储帧封装 + 完整性校验」层（纯 C，可编入整机镜像）。
 *
 * 归属与边界（docs/32 §6、§8，Agent 02 独占本文件及 lock_store_frame.c）：
 *   - 把 lock_access 产出的纯文本快照整体封装为
 *       [magic(4) | seq(4) | payload_len(4) | crc32(4) | payload(payload_len)]  (小端)
 *     再通过注入的 lock_store_medium_t 落到具体介质（主机=内存夹；板端=W25Q128 隔离区）。
 *   - lock_access 的文本格式只做「行语义/版本」校验，缺整体长度与 CRC；本层补上
 *     「magic + 长度一致 + CRC32」三重完整性，任何损坏/截断/半写一律判为读失败（ERR），
 *     绝不把语义未知数据交给 lock_access，也不把「有内容但已损坏」误判为「首次空白」。
 *   - 单槽 fail-closed：掉电/半写后该帧 CRC/长度不符 → 读失败，设备进入「存储不可用」，
 *     不回退旧权限（旧快照）也不装载演示默认授权。
 *   - 有界零拷贝：读写均不分配 8 KiB 级局部数组。read 直接复用调用方缓冲（cap 需容纳
 *     整帧，返回前把 payload 前移到 buf 起始）；write 只放 16 B 帧头在栈上，payload
 *     直接以调用方指针交给介质，由介质按「帧头 + 载荷」两段编程，整机栈占用为常数级。
 *   - LOCK_STORE_MEDIUM_MAX 按演示规模限制为单个 4 KiB 数据扇区（含 16 B 帧头，
 *     载荷上限 4080 B）；超出即拒绝，不写未知区域。
 *
 * 保存失败与重载语义（与 01 lock_integ 管理入口统一）：
 *   - write 仅在介质完成擦除+编程+读回校验后返回 0；任何失败返回负值，调用方
 *     （lock_access_flush）映射为 LOCK_ACCESS_ERR_STORE(-5)，不得报保存成功。
 *   - 写失败后旧快照可能仍完整（擦除前失败），也可能已损坏（擦除/编程/校验阶段失败）。
 *     本层在实例内记录 write_failed：一旦发生过写失败，即使介质当前仍是空白，read 也返回
 *     ERR（而不是 NOTFOUND=1），杜绝「保存失败后重载 → 装演示默认权限」。
 *   - 重载结果约定：read 返回 OK(0) = 旧快照恢复成功；返回 ERR(<0) = 旧快照不可用，
 *     调用方必须保持失败关闭（不声称回滚成功、不恢复默认授权）；只有从未写过且本实例
 *     未发生写失败时才返回 NOTFOUND(1)（首次启动）。
 */

#define LOCK_STORE_FRAME_MAGIC   0x53414C31u /* 'LAS1'：Lock Access Store frame v1 */
#define LOCK_STORE_FRAME_HEADER  16u         /* magic+seq+len+crc 固定 16 字节 */
#define LOCK_STORE_MEDIUM_MAX    4096u       /* 单槽最大字节（含头）：一个 4 KiB 数据扇区 */

/* 介质抽象（由调用方实现）。read 语义必须严格区分三种结果：
 *   0  = 读到内容（*out_len 为实际字节数，可能是 < 头的损坏内容）；
 *   1  = 介质从未写入/已擦除空白（首启动，可装演示数据）；
 *  <0  = 路径/总线/读错误。
 * 关键：写过后再损坏必须返回 0（带实际短长度），不得返回 1，否则会被当成首次而装载默认权限。
 *
 * write 采用「帧头 + 载荷」两段式，介质无需调用方提供连续整帧缓冲：
 *   header/header_len 为 16 B 帧头（栈上）；payload/payload_len 直接指向 lock_access 快照。
 *   介质必须先把两段落到同一槽（header 在槽起始，payload 紧随其后），全部编程并读回校验
 *   成功才返回 0；任一阶段失败返回负值。 */
typedef struct
{
    int (*read)(void *ctx, uint8_t *buf, uint32_t cap, uint32_t *out_len);
    int (*write)(void *ctx, const uint8_t *header, uint32_t header_len,
                 const uint8_t *payload, uint32_t payload_len);
    uint32_t capacity;   /* 介质可用字节数（须 >= LOCK_STORE_FRAME_HEADER + 1） */
    void *ctx;
} lock_store_medium_t;

typedef struct
{
    lock_store_medium_t medium;
    uint32_t seq;        /* 提交序号（成功写后自增）。 */
    uint8_t  write_failed; /* 1=本实例发生过写失败：后续 read 不得再判 NOTFOUND。 */
} lock_store_frame_t;

/* 初始化：拷贝 medium，seq/write_failed 归零。 */
void lock_store_frame_init(lock_store_frame_t *f, const lock_store_medium_t *medium);

/* 绑定为 lock_access_store_t（out->ctx 指向 f，f 生命周期由调用方保证）。 */
void lock_store_frame_bind(lock_store_frame_t *f, lock_access_store_t *out);

/* 标准 CRC-32（IEEE 802.3，反射多项式 0xEDB88320），用于完整性校验。 */
uint32_t lock_store_frame_crc32(const uint8_t *data, uint32_t len);

#endif /* LOCK_STORE_FRAME_H */
