/*
 * net_mbedtls_config.h —— 板端 TLS 1.3 双向认证客户端的最小 Mbed TLS 3.6.8 配置。
 *
 * 依据：docs/04 §1（TLS 1.3 双向证书、禁用 0-RTT/降级、设备验证服务端证书链/有效期/
 *       预配名称）、docs/07 §2（每锁独立客户端证书、禁止跳过证书日期检查）。
 * 编译方式：-DMBEDTLS_CONFIG_FILE='"net_mbedtls_config.h"'（Keil 工程 Define 由 01 加入）。
 *
 * 安全边界：
 *   - 只启用 TLS 1.3（不启用 TLS 1.2，禁止降级）与纯临时 ECDHE 密钥交换（不启用 PSK/0-RTT）；
 *   - 只启用 ECDSA P-256 / SHA-256 / AES-128-GCM（设备与服务端证书均为 EC P-256）；
 *   - X.509 解析与校验证书链/有效期/主机名由 net_tls.c 强制 REQUIRED；
 *   - 时间源由 net_time（bsp_rtc + 本地可信标记）注入，未可信时 net_tls 拒绝握手；
 *   - 随机源由硬件 RNG 注入（外部 RNG），不使用 /dev/urandom 或可预测软件 PRNG；
 *   - 内存使用静态缓冲池（memory_buffer_alloc），不依赖 MicroLIB 堆。
 */
#ifndef NET_MBEDTLS_CONFIG_H
#define NET_MBEDTLS_CONFIG_H

/* ---- 平台与时间（由 net_tls.c / net_mbedtls_port.c 提供） ---- */
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_TIME_ALT
#define MBEDTLS_PLATFORM_GMTIME_R_ALT
#define MBEDTLS_PLATFORM_MS_TIME_ALT
#define MBEDTLS_PLATFORM_EXIT_ALT
/* 避免 platform.o 默认初始值引用 libc 的 time()/exit()（MicroLIB 无 time）；
 * 实际回调由 net_tls.c 在 net_tls_init() 中注入（时间=可信 RTC，退出=停机失败关闭）。 */
#define MBEDTLS_PLATFORM_STD_TIME 0
#define MBEDTLS_PLATFORM_STD_EXIT 0
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_MEMORY_BUFFER_ALLOC_C
#define MBEDTLS_MEMORY_DEBUG

/* ---- PSA（TLS 1.3 需要；随机源由外部 RNG 回调提供） ---- */
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG

/* ---- 密码算法（仅 ECDSA P-256 + SHA-256 + AES-128-GCM） ---- */
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
/* P-256（NIST 素数域）专用快速模约减；不改变曲线/密钥/认证要求，仅替代通用 mpi_mod_mpi 路径。 */
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_GCM_C
#define MBEDTLS_HKDF_C
#define MBEDTLS_MD_C
#define MBEDTLS_OID_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PKCS5_C
#define MBEDTLS_SHA256_C

/* ---- TLS 1.3 客户端（仅纯临时密钥交换，禁用 PSK/0-RTT/兼容模式） ---- */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#define MBEDTLS_SSL_CIPHERSUITES MBEDTLS_TLS1_3_AES_128_GCM_SHA256

/* ---- X.509 证书链/有效期/名称校验 ---- */
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C

/* ---- 资源约束（实测见 docs/40） ---- */
#define MBEDTLS_SSL_IN_CONTENT_LEN  2048
/* 出站 1536：TLS 记录（含 5B 头 + tag）不超过 ESP-01 CIPSEND 单次 2048 上限；
 * 超过 1536 的应用写入由 Mbed TLS 自动分片；入站保持 2048 容纳网关 v6 最大帧。 */
#define MBEDTLS_SSL_OUT_CONTENT_LEN 1536
#define MBEDTLS_MPI_MAX_SIZE 32
#define MBEDTLS_ECP_WINDOW_SIZE 2
#define MBEDTLS_ECP_FIXED_POINT_OPTIM 0

#endif /* NET_MBEDTLS_CONFIG_H */
