/*
 * net_tls —— 板端 TLS 1.3 双向认证客户端（Mbed TLS 3.6.8 最小配置 + 非阻塞字节流适配）。
 *
 * 依据：docs/04 §1（ESP8266 只搬二进制流，TLS 端点在 MCU 与 Node；TLS 1.3 双向证书，
 *       禁用 0-RTT 与降级；设备验证服务端证书链/有效期/预配名称；握手限 8 秒）、
 *       docs/07 §2（冷启动需可信时间基准，禁止跳过证书日期检查）。
 *
 * 职责：
 *   - 只做 TLS：不解析 v6 业务帧（由 net_board 负责）；
 *   - 发送经 cfg.tx（板端绑定 net_esp_sta_send），接收由调用方把 +IPD 密文字节喂入
 *     net_tls_feed()，发送完成由调用方转发 net_tls_on_tx_done()；
 *   - 非阻塞状态机：net_tls_loop() 周期推进握手，WANT_READ/WANT_WRITE 不阻塞任务；
 *   - 握手前必须 cfg.time_now() 返回非 0（可信时间），否则 NET_TLS_ERR_TIME，绝不跳过校验；
 *   - 只启用 TLS 1.3 + ECDHE + ECDSA P-256 + AES-128-GCM-SHA256，authmode=REQUIRED；
 *   - 静态内存池（NET_TLS_POOL_BYTES），不依赖堆；单实例运行（板端仅一条设备链路）。
 */
#ifndef NET_TLS_H
#define NET_TLS_H

#include <stdint.h>
#include <stddef.h>

#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/pk.h"

#define NET_TLS_RX_BUF_SIZE   4096u
#define NET_TLS_TX_BUF_SIZE   2048u
#define NET_TLS_POOL_BYTES    (24u * 1024u) /* 主机实测握手峰值 15008 B，留 ~9 KB 余量 */
#define NET_TLS_DEFAULT_HANDSHAKE_TIMEOUT_MS 8000u

/* net_tls_loop / net_tls_state 状态。 */
#define NET_TLS_IDLE         0
#define NET_TLS_HANDSHAKING  1
#define NET_TLS_ESTABLISHED  2
#define NET_TLS_CLOSED       3
#define NET_TLS_ERROR        4

/* 错误码（负值）。 */
#define NET_TLS_ERR_ARG       (-1)
#define NET_TLS_ERR_STATE     (-2)
#define NET_TLS_ERR_TIME      (-3)  /* 无可信时间，拒绝握手 */
#define NET_TLS_ERR_CERT      (-4)  /* 证书/私钥/CA 解析失败 */
#define NET_TLS_ERR_HANDSHAKE (-5)  /* 握手失败（含证书校验/身份/算法不匹配） */
#define NET_TLS_ERR_TIMEOUT   (-6)  /* 握手超时 */
#define NET_TLS_ERR_CLOSED    (-7)  /* 对端关闭/已关闭 */
#define NET_TLS_ERR_OVERFLOW  (-8)  /* 接收环溢出（链路失步） */
#define NET_TLS_ERR_IO        (-9)  /* 发送失败/内部错误 */

/* cfg.tx 返回值：0=已受理；NET_TLS_IO_BUSY=暂时忙（稍后重试）；其他负值=失败。 */
#define NET_TLS_IO_BUSY       (-100)

typedef struct
{
    /* PEM 文本（NUL 结尾）；len=0 时内部按 strlen+1 计算。 */
    const char *ca_pem;
    size_t      ca_pem_len;
    const char *cert_pem;
    size_t      cert_pem_len;
    const char *key_pem;
    size_t      key_pem_len;
    /* 预配服务端名称（用于 SNI 与证书 SAN/CN 校验），不可为空。 */
    const char *server_name;

    /* 发送一个 TLS 记录到传输层（板端 net_esp_sta_send）。 */
    void *io;
    int (*tx)(void *io, const uint8_t *data, size_t len);

    /* 密码学随机源（板端硬件 RNG）；返回 0 成功。 */
    void *rng_ctx;
    int (*rng)(void *rng_ctx, uint8_t *out, size_t len);

    /* 可信 UTC 秒来源（板端 net_time_now）；返回 0 表示不可信，握手被拒绝。 */
    void *time_ctx;
    uint32_t (*time_now)(void *time_ctx);

    /* 单调毫秒时基（可选；板端提供 xTaskGetTickCount，主机测试留空回退 loop 入参）。
     * 用于在长耗时握手调用返回后取真实时间判定是否超时；握手计时起点在 init 入口。 */
    void *mono_ctx;
    uint32_t (*mono_ms)(void *mono_ctx);

    uint32_t handshake_timeout_ms; /* 0=默认 8000 ms；从 net_tls_init 入口起算 */
} net_tls_cfg_t;

typedef struct net_tls
{
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config  conf;
    mbedtls_x509_crt    ca;
    mbedtls_x509_crt    own_cert;
    mbedtls_pk_context  own_key;
    net_tls_cfg_t       cfg;

    int      state;
    int      last_error;
    uint32_t handshake_started_ms;
    uint8_t  handshake_timer_started;
    uint32_t verify_flags;

    /* 接收环形缓冲（+IPD 密文 → mbedtls）。 */
    uint8_t  rx_buf[NET_TLS_RX_BUF_SIZE];
    uint16_t rx_head;
    uint16_t rx_tail;
    uint16_t rx_count;

    /* 发送暂存（mbedtls 记录 → ESP CIPSEND 异步完成）。 */
    uint8_t  tx_buf[NET_TLS_TX_BUF_SIZE];
    uint16_t tx_len;
    uint8_t  tx_state;   /* 0=空闲 1=待启动 2=在途 3=成功 4=失败 */
    uint8_t  mbed_inited;
    uint8_t  cert_inited;
    uint8_t  conf_inited;
    uint8_t  ssl_inited;
#ifdef NET_TLS_DIAG
    /* 诊断构建专用计数（最终候选镜像不编译这些字段）。 */
    uint32_t diag_conn;      /* 连接序号 */
    uint32_t diag_now_ms;
    uint16_t diag_req_len;   /* 本次 send 请求长度 */
    uint16_t diag_tx_ok;     /* 本连接成功结算次数 */
    uint32_t diag_rx_fed;    /* 本连接喂入字节 */
#endif
} net_tls_t;

#ifdef NET_TLS_DIAG
/*
 * 诊断快照（docs/44 §3.1）：独立于会被释放的 TLS 上下文，每连接只记录首个异常，
 * 另保留上一轮快照。只记录数字，不记录收发载荷明文/密文。
 */
typedef struct
{
    uint32_t conn;        /* 连接序号（每次 net_tls_init 递增） */
    uint32_t now_ms;      /* 最近一次 net_tls_loop 的单调毫秒 */
    int32_t  rc;          /* 完整有符号返回码 */
    int32_t  hs_rc;       /* mbedtls_ssl_handshake 返回的完整 rc */
    int32_t  io_rc;       /* 板端传输层原始返回（diag_note_io 回填） */
    int8_t   reason;      /* 命中分支编号（见 net_tls.c tls_diag_record 注释） */
    uint8_t  phase;       /* mbedtls 握手状态机阶段（ssl.private_state） */
    uint8_t  tx_state;    /* 0..4 */
    uint8_t  last_tx_ok;  /* 0xFF 未结算；1 成功；0 失败 */
    uint16_t req_len;     /* 本次 send 请求长度 */
    uint16_t tx_len;      /* 暂存长度 */
    uint16_t rx_count;    /* 接收环剩余字节 */
    uint32_t rx_fed;      /* 本连接累计喂入字节 */
    uint16_t tx_ok;       /* 本连接累计 SEND OK 次数 */
} net_tls_diag_t;

/* 读取当前连接首个异常与上一轮快照；*seq 每次产生新快照递增（供打印去重）。 */
void net_tls_diag_peek(net_tls_diag_t *cur, net_tls_diag_t *prev, uint32_t *seq);
/* 板端传输层回填最近一次原始返回码 / 异步发送结果。 */
void net_tls_diag_note_io(int rc);
void net_tls_diag_note_tx(int ok);
#endif

/* 初始化内存池（幂等；首次调用前不得使用任何 mbedtls 接口）。 */
void net_tls_mem_init(void);

/* 配置并初始化 TLS 客户端；不发起握手（由 net_tls_loop 推进）。0=成功，负值见错误码。 */
int net_tls_init(net_tls_t *tls, const net_tls_cfg_t *cfg);

/* 喂入来自 +IPD 的密文字节；返回接收字节数，<0 表示溢出/参数错（链路应断开重建）。 */
int net_tls_feed(net_tls_t *tls, const uint8_t *data, size_t len);

/* 传输层发送完成通知（net_esp_sta on_tx_done 转发）：ok=1 成功，0 失败。 */
void net_tls_on_tx_done(net_tls_t *tls, int ok);

/* 周期推进握手与超时（非阻塞）；返回当前状态（NET_TLS_*）。 */
int net_tls_loop(net_tls_t *tls, uint32_t now_ms);

/* 解密后读取应用数据：>0 字节数；0=暂无数据（WANT_READ/WRITE）；<0 错误/关闭。 */
int net_tls_read(net_tls_t *tls, uint8_t *out, size_t cap);

/* 加密发送应用数据：>0 已消耗字节数（可小于 len）；0=忙（稍后重试）；<0 错误。 */
int net_tls_write(net_tls_t *tls, const uint8_t *data, size_t len);

/* 当前状态 / 最近错误码。 */
int net_tls_state(const net_tls_t *tls);
int net_tls_last_error(const net_tls_t *tls);

/* 关闭并释放 mbedtls 对象（幂等）；可选发送 close_notify（尽力而为）。 */
void net_tls_close(net_tls_t *tls);

/* 内存池统计（主机/诊断测量握手峰值用）：cur/max 可为 NULL。 */
void net_tls_pool_usage(size_t *cur, size_t *max);

#endif /* NET_TLS_H */
