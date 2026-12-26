#ifndef LOCK_STORE_FRAME_H
#define LOCK_STORE_FRAME_H

#include <stdint.h>
#include "lock_access.h"

/*
 * lock_store_frame — 人员凭据快照的「存储帧封装 + 完整性校验」层（介质无关，主机参考实现）。
 *
 * 归属与边界（docs/32 §6/§10.5、docs/27 §8）：原由 Agent 02 编写；第 38 轮 01 集成时迁至
 * firmware/include + firmware/src/app 并改为对象内 1 KiB 有界缓冲，改动待 02 复核确认。
 *   - 本层把 lock_access 产出的纯文本快照整体封装为
 *       [magic(4) | seq(4) | payload_len(4) | crc32(4) | payload(payload_len)]  (小端)
 *     再通过注入的 lock_store_medium_t 落到具体介质（主机=内存夹；板端=W25Q128 隔离区，待核实）。
 *   - lock_access 的文本格式只做「行语义/版本」校验，缺整体长度与 CRC；尾部截断落在行边界时会
 *     静默接受不完整清单（可能漏掉撤销记录）。本层补上「magic + 长度一致 + CRC32」三重完整性，
 *     任何损坏/截断/半写一律判为读失败（ERR），绝不把语义未知数据交给 lock_access，
 *     也不把「有内容但已损坏」的介质误判为「首次空白(NOTFOUND)」，从而杜绝静默装载演示默认权限。
 *   - 单槽 fail-closed：写入直接覆盖同一槽。掉电/半写后该帧 CRC/长度不符 → 读失败，设备进入
 *     「存储不可用」而非回退到旧权限（旧快照）。双槽 A/B 能保证「始终有可用旧状态」，但掉电回退旧
 *     快照=已撤销权限复活，对本项目安全口径不可接受，故不采用（见 docs/32 §6 缺口 L2-G5）。
 *   - 真实板端介质（W25Q128 SPI1 隔离区、容量/起止地址/擦写粒度）尚未核实（docs/03 §5，
 *     docs/26 §3），因此本层只在主机内存介质上验证逻辑；板端接入必须由 01/H1 先核实布局再填
 *     lock_store_medium_t，禁止指向未知区域。
 *
 * 板端有界实现（01 集成）：帧读写缓冲改为对象内静态数组 LOCK_STORE_FRAME_BUF_MAX，
 * 不再在调用栈上放 8 KiB 局部数组（Input 任务栈仅 2 KiB）；演示规模快照约 100~230 B，
 * 1 KiB 上限足够。超过上限的写入返回失败（fail-closed），绝不截断或报成功。
 */

#define LOCK_STORE_FRAME_MAGIC   0x53414C31u /* 'LAS1'：Lock Access Store frame v1 */
#define LOCK_STORE_FRAME_HEADER  16u         /* magic+seq+len+crc 固定 16 字节 */
#define LOCK_STORE_MEDIUM_MAX    8192u       /* 适配器数据区容量上限（含头）；主机演示快照约数百字节 */
#define LOCK_STORE_FRAME_BUF_MAX 1024u       /* 帧缓冲上限（16 B 头 + 1008 B 负载），对象内静态分配 */

/* 介质抽象（由调用方实现）。read 语义必须严格区分三种结果：
 *   0  = 读到内容（*out_len 为实际字节数，可能是 < 头的损坏内容）；
 *   1  = 介质从未写入/已擦除空白（首启动，可装演示数据）；
 *  <0  = 路径/总线/读错误。
 * 关键：写过后再损坏必须返回 0（带实际短长度），不得返回 1，否则会被当成首次而装载默认权限。 */
typedef struct
{
    int (*read)(void *ctx, uint8_t *buf, uint32_t cap, uint32_t *out_len);
    int (*write)(void *ctx, const uint8_t *buf, uint32_t len);
    uint32_t capacity;   /* 介质可用字节数（须 >= LOCK_STORE_FRAME_HEADER） */
    void *ctx;
} lock_store_medium_t;

typedef struct
{
    lock_store_medium_t medium;
    uint32_t seq;        /* 提交序号（成功写后自增；为未来双槽/A-B 预留）。 */
    uint8_t  buf[LOCK_STORE_FRAME_BUF_MAX]; /* 帧读写有界工作区（单实例/串行调用，不占任务栈）。 */
} lock_store_frame_t;

/* 初始化：拷贝 medium，seq 归零。 */
void lock_store_frame_init(lock_store_frame_t *f, const lock_store_medium_t *medium);

/* 绑定为 lock_access_store_t（out->ctx 指向 f，f 生命周期由调用方保证）。 */
void lock_store_frame_bind(lock_store_frame_t *f, lock_access_store_t *out);

/* 标准 CRC-32（IEEE 802.3，反射多项式 0xEDB88320），用于完整性校验。 */
uint32_t lock_store_frame_crc32(const uint8_t *data, uint32_t len);

#endif /* LOCK_STORE_FRAME_H */
