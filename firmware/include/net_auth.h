/*
 * net_auth —— 管理口令加盐验证（PBKDF2-HMAC-SHA256，常量时间比较）。
 *
 * 依据 docs/07 §3：管理口令仅保存独立加盐、带成本参数的验证值，不保存明文。
 * 验证值由本地配对工具（tools/net-provision.mjs）生成并写入不进仓库的
 * firmware/config/net_provision.local.h；本模块只做校验，不落盘/不打印口令。
 */
#ifndef NET_AUTH_H
#define NET_AUTH_H

#include <stdint.h>
#include <stddef.h>

#define NET_AUTH_SALT_MAX  16u
#define NET_AUTH_HASH_MAX  32u
#define NET_AUTH_ERR_ARG   (-1)

typedef struct
{
    const uint8_t *salt;
    uint8_t        salt_len;
    const uint8_t *hash;
    uint8_t        hash_len;
    uint32_t       iterations;
} net_auth_cfg_t;

/*
 * 校验口令：1=匹配，0=不匹配，<0=参数/配置错误。
 * password 为 UTF-8 字节序列（不要求 NUL，长度显式给出）。
 */
int net_auth_verify_pbkdf2_sha256(const net_auth_cfg_t *cfg,
                                  const char *password, size_t len);

/*
 * 由调用方提供的新盐派生 PBKDF2-HMAC-SHA256 摘要（用于改密：盐由上层用真随机源生成）。
 * salt_len 必须 1..NET_AUTH_SALT_MAX，iterations 1..1000000。返回 1=成功，<0=参数/计算错误。
 * out 必须为 NET_AUTH_HASH_MAX 字节；失败时清零。绝不打印口令/摘要。
 */
int net_auth_derive_pbkdf2_sha256(const uint8_t *salt, uint8_t salt_len, uint32_t iterations,
                                  const char *password, size_t len,
                                  uint8_t out[NET_AUTH_HASH_MAX]);

#endif /* NET_AUTH_H */
