/*
 * 本项目 Mbed TLS 配置入口（覆盖官方默认 mbedtls_config.h）。
 * 实际裁剪配置见 firmware/include/net_mbedtls_config.h（由 net_tls.c/net_auth.c 共用）。
 * 这样 Keil 工程无需额外字符串宏 -DMBEDTLS_CONFIG_FILE，默认构建也不会启用 Mbed TLS。
 */
#ifndef NET_MBEDTLS_CONFIG_INCLUDED
#define NET_MBEDTLS_CONFIG_INCLUDED
#include "net_mbedtls_config.h"
#endif
