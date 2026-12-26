# Mbed TLS 3.6.8（板端最小裁剪）

| 项目 | 内容 |
|---|---|
| 版本 | 3.6.8（`MBEDTLS_VERSION_STRING "3.6.8"`，2025-07 发布，3.6 LTS 系列最新补丁） |
| 来源 | <https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2> |
| 发行包 SHA-256 | `bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b` |
| 许可证 | Apache-2.0 OR GPL-2.0-or-later（本项目按 Apache-2.0 使用，见 `LICENSE`） |
| 维护状态 | 3.6 为 LTS 分支，上游承诺维护至 2027-03（`BRANCHES.md`）；2026-12 时点仍受维护。后续可选迁移 4.x LTS，不在本轮范围 |
| 引入日期 | 2026-12-26（v0.4.0/N1） |
| 引入人 | 网络接入 |

## 为什么选 3.6.8

- 用户/计划要求引入适合 ARMCC 5 的 Mbed TLS 3.6 系列；3.6.8 是该系列当前最新补丁。
- 3.6 已内置 TLS 1.3 客户端/服务端与 PSA crypto，支持 ECDSA P-256、X.509 证书链与有效期校验，
  满足 [docs/04](../../../docs/04-通信协议.md)「TLS 1.3 双向证书、禁用 0-RTT 与降级」要求。
- ARMCC 5.05u1 实测可编译本目录全部 57 个 `.c`（`--c99 --cpu=Cortex-M4 --apcs=interwork -O1`，0 错误；
  `build_info.h` 已内置 `__ARMCC_VERSION` 兼容分支）。
- 采用静态内存池（`MBEDTLS_MEMORY_BUFFER_ALLOC_C`）+ 外部 RNG + 外部时间，不依赖 MicroLIB 堆、
  `/dev/urandom` 或 newlib `gmtime_r`，适合 STM32F407 + Keil MDK。

## 裁剪范围

配置见 [`firmware/include/net_mbedtls_config.h`](../../include/net_mbedtls_config.h)：
只启用 TLS 1.3 客户端 + 纯临时 ECDHE + ECDSA P-256 + SHA-256 + AES-128-GCM + X.509/PEM 解析 +
PSA（外部 RNG）+ PBKDF2-HMAC-SHA256（管理口令校验）。禁用 TLS 1.2、RSA、PSK、0-RTT、会话票据、
DTLS、服务端、调试输出与文件系统存储。

本目录只保留上述配置实际需要的源码（共 57 个 `.c` + 全部公共/内部头文件）：

```
library/: aes asn1parse asn1write base64 bignum bignum_core bignum_mod bignum_mod_raw
          block_cipher cipher cipher_wrap constant_time ecdh ecdsa ecp ecp_curves error
          gcm hkdf md memory_buffer_alloc oid pem pk pk_ecc pk_wrap pkparse pkwrite
          platform platform_util pkcs5 psa_crypto psa_crypto_aead psa_crypto_cipher
          psa_crypto_client psa_crypto_driver_wrappers_no_static psa_crypto_ecp
          psa_crypto_hash psa_crypto_mac psa_crypto_random psa_crypto_rsa
          psa_crypto_slot_management psa_crypto_storage psa_util sha256
          ssl_ciphersuites ssl_client ssl_msg ssl_ticket ssl_tls ssl_tls13_client
          ssl_tls13_generic ssl_tls13_keys version version_features x509 x509_crt
```

未引入 `net_sockets.c`（传输由 `net_tls.c` 的 `+IPD`/`CIPSEND` 非阻塞 BIO 适配提供）、
`entropy.c`/`ctr_drbg.c`（随机源为 STM32F407 硬件 RNG 外部注入）、`timing.c`（不启用计时防侧信道模块）、
`3rdparty/`（不启用 Everest/p256-m 备选实现）、`programs/`、`tests/`、`scripts/`、`docs/`。

## 本仓库的接入点（升级/替换时需同步）

- 配置文件：`firmware/include/net_mbedtls_config.h`（Keil 需加
  `-DMBEDTLS_CONFIG_FILE='"net_mbedtls_config.h"'` 与包含路径）。
- 平台回调（`net_tls.c`）：`mbedtls_platform_set_time`（可信时间，来自 `net_time`）、
  `mbedtls_platform_gmtime_r`（不依赖 libc）、`mbedtls_ms_time`、
  `mbedtls_psa_external_get_random`（硬件 RNG 注入）。
- 内存池：`net_tls.c` 静态 24 KiB（主机实测 TLS 1.3 双向握手峰值 15008 B）。
- 升级步骤：下载对应 release 包 → 核对 SHA-256 → 覆盖 `include/`、`library/` 中上述文件 →
  重新用 ARMCC 5 编译全部 `library/*.c` 与 `net_tls.c/net_auth.c` → 跑
  `bash tools/run-net-v6-tests.sh`（真实 Node 网关 TLS 1.3 双向认证 + v6 链路）→ 记录新版本资源表。
- 禁止在本目录写入任何站点 WiFi 口令、设备私钥、管理口令或本地证书；配对产物只写入
  `.security/net/`、`firmware/config/net_provision.local.h` 与 `firmware/include/net_link.local.h`（均已 gitignore）。

## 第 42 轮整机集成适配（勿在升级时丢失）

- 每个 `library/*.c` 顶部/底部加了编译门控 `#if defined(LOCK_INTEG) || defined(NET_MBEDTLS_BUILD)`：
  默认 Keil 构建不编译 Mbed TLS（保持默认 HEX 零回归），`LOCK_INTEG` 整机联网构建才编译；
  主机测试脚本用 `-DNET_MBEDTLS_BUILD`。升级覆盖 vendor 源后需重新加门控。
- `include/mbedtls/mbedtls_config.h` 已替换为转发到 `firmware/include/net_mbedtls_config.h` 的入口
  （Keil 无需字符串宏 `MBEDTLS_CONFIG_FILE`）。
- `net_mbedtls_config.h` 出站分片 `MBEDTLS_SSL_OUT_CONTENT_LEN=1536`（记录不超过 ESP CIPSEND 2048）；
  `MBEDTLS_PLATFORM_STD_TIME/STD_EXIT=0` + `MBEDTLS_PLATFORM_EXIT_ALT`，由 `net_tls_init()` 注入
  可信时间与停机回调，不依赖 MicroLIB `time()/exit()`。
