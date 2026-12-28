#if defined(LOCK_INTEG) || defined(NET_HOST_TEST)
/*
 * net_auth —— 管理口令加盐验证（PBKDF2-HMAC-SHA256，常量时间比较）。
 */
#include <string.h>

#include "net_auth.h"

#include "mbedtls/build_info.h"
#include "mbedtls/md.h"
#include "mbedtls/pkcs5.h"

int net_auth_verify_pbkdf2_sha256(const net_auth_cfg_t *cfg,
                                  const char *password, size_t len)
{
    uint8_t out[NET_AUTH_HASH_MAX];
    uint8_t diff = 0u;
    size_t i;
    int rc;

    if ((cfg == NULL) || (password == NULL) || (cfg->salt == NULL) || (cfg->hash == NULL) ||
        (cfg->salt_len == 0u) || (cfg->salt_len > NET_AUTH_SALT_MAX) ||
        (cfg->hash_len != NET_AUTH_HASH_MAX) || (cfg->iterations == 0u) ||
        (cfg->iterations > 1000000u))
    {
        return NET_AUTH_ERR_ARG;
    }
    memset(out, 0, sizeof(out));
    rc = mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256,
                                       (const unsigned char *)password, len,
                                       cfg->salt, (size_t)cfg->salt_len,
                                       (unsigned int)cfg->iterations,
                                       (uint32_t)cfg->hash_len, out);
    if (rc != 0)
    {
        memset(out, 0, sizeof(out));
        return NET_AUTH_ERR_ARG;
    }
    for (i = 0u; i < (size_t)cfg->hash_len; i++)
    {
        diff |= (uint8_t)(out[i] ^ cfg->hash[i]);
    }
    memset(out, 0, sizeof(out));
    return (diff == 0u) ? 1 : 0;
}

int net_auth_derive_pbkdf2_sha256(const uint8_t *salt, uint8_t salt_len, uint32_t iterations,
                                  const char *password, size_t len,
                                  uint8_t out[NET_AUTH_HASH_MAX])
{
    int rc;

    if ((salt == NULL) || (password == NULL) || (out == NULL) ||
        (salt_len == 0u) || (salt_len > NET_AUTH_SALT_MAX) ||
        (iterations == 0u) || (iterations > 1000000u))
    {
        if (out != NULL) { memset(out, 0, NET_AUTH_HASH_MAX); }
        return NET_AUTH_ERR_ARG;
    }
    memset(out, 0, NET_AUTH_HASH_MAX);
    rc = mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256,
                                       (const unsigned char *)password, len,
                                       salt, (size_t)salt_len,
                                       (unsigned int)iterations,
                                       (uint32_t)NET_AUTH_HASH_MAX, out);
    if (rc != 0)
    {
        memset(out, 0, NET_AUTH_HASH_MAX);
        return NET_AUTH_ERR_ARG;
    }
    return 1;
}

#endif /* LOCK_INTEG || NET_HOST_TEST */
