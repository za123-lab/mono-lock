#if defined(LOCK_INTEG) || defined(NET_HOST_TEST)
/*
 * net_tls —— 板端 TLS 1.3 双向认证客户端（Mbed TLS 3.6.8 + 非阻塞 BIO 适配）。
 */
#include <string.h>
#include <time.h>

#include "net_tls.h"

#include "mbedtls/build_info.h"
#include "mbedtls/platform.h"
#include "mbedtls/platform_time.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/memory_buffer_alloc.h"
#include "mbedtls/ssl_ciphersuites.h"
#include "psa/crypto.h"

/* Mbed TLS 专用错误（非 WANT_*，按致命错误处理）。 */
#define TLS_ERR_BIO (-0x7F01)

static uint8_t s_pool[NET_TLS_POOL_BYTES];
static uint8_t s_mem_inited;
static uint8_t s_psa_inited;
static net_tls_t *s_active;

static const int s_ciphersuites[] = {
    MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
    0
};

static size_t pem_len(const char *pem, size_t given)
{
    if (pem == NULL)
    {
        return 0u;
    }
    if (given != 0u)
    {
        return given;
    }
    return strlen(pem) + 1u;
}

void net_tls_mem_init(void)
{
    if (s_mem_inited == 0u)
    {
        mbedtls_memory_buffer_alloc_init(s_pool, sizeof(s_pool));
        s_mem_inited = 1u;
    }
}

/* ---- Mbed TLS 平台回调（时间 / gmtime / 随机源） ---- */

/* Mbed TLS 内部不变量失败（非普通分配失败）时停机失败关闭，不跳步继续。 */
static void tls_platform_exit(int status)
{
    (void)status;
    for (;;)
    {
    }
}

static mbedtls_time_t tls_platform_time(mbedtls_time_t *tt)
{
    uint32_t sec = 0u;

    if ((s_active != NULL) && (s_active->cfg.time_now != NULL))
    {
        sec = s_active->cfg.time_now(s_active->cfg.time_ctx);
    }
    if (tt != NULL)
    {
        *tt = (mbedtls_time_t)sec;
    }
    return (mbedtls_time_t)sec;
}

mbedtls_ms_time_t mbedtls_ms_time(void)
{
    return (mbedtls_ms_time_t)tls_platform_time(NULL) * 1000;
}

static int64_t tls_floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if (((a % b) != 0) && ((a < 0) != (b < 0)))
    {
        q--;
    }
    return q;
}

/*
 * UTC 秒 -> struct tm（不依赖 newlib/MicroLIB 的 gmtime_r）。
 * 算法：Howard Hinnant civil_from_days（1970-01-01 起天数，支持 1970..2099）。
 */
struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *tt, struct tm *tm_buf)
{
    int64_t sec;
    int64_t days;
    int64_t rem;
    int64_t z;
    int64_t era;
    int64_t doe;
    int64_t yoe;
    int64_t y;
    int64_t doy;
    int64_t mp;
    int64_t d;
    int64_t m;
    int64_t wday;

    if ((tt == NULL) || (tm_buf == NULL))
    {
        return NULL;
    }
    sec = (int64_t)(*tt);
    days = sec / 86400;
    rem = sec % 86400;

    z = days + 719468;
    era = tls_floor_div(z, 146097);
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2) ? 1 : 0;
    wday = (days + 4) % 7; /* 1970-01-01 为周四 */
    if (wday < 0)
    {
        wday += 7;
    }

    memset(tm_buf, 0, sizeof(*tm_buf));
    tm_buf->tm_year = (int)(y - 1900);
    tm_buf->tm_mon = (int)(m - 1);
    tm_buf->tm_mday = (int)d;
    tm_buf->tm_hour = (int)(rem / 3600);
    tm_buf->tm_min = (int)((rem % 3600) / 60);
    tm_buf->tm_sec = (int)(rem % 60);
    tm_buf->tm_wday = (int)wday;
    tm_buf->tm_yday = (int)(doy);
    return tm_buf;
}

psa_status_t mbedtls_psa_external_get_random(
    mbedtls_psa_external_random_context_t *context,
    uint8_t *output, size_t output_size, size_t *output_length)
{
    (void)context;
    if ((output == NULL) || (output_length == NULL))
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    *output_length = 0u;
    if ((s_active == NULL) || (s_active->cfg.rng == NULL))
    {
        return PSA_ERROR_INSUFFICIENT_ENTROPY;
    }
    if (s_active->cfg.rng(s_active->cfg.rng_ctx, output, output_size) != 0)
    {
        return PSA_ERROR_INSUFFICIENT_ENTROPY;
    }
    *output_length = output_size;
    return PSA_SUCCESS;
}

static int tls_rng_cb(void *ctx, unsigned char *out, size_t len)
{
    net_tls_t *tls = (net_tls_t *)ctx;

    if ((tls == NULL) || (tls->cfg.rng == NULL) || (out == NULL))
    {
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    if (tls->cfg.rng(tls->cfg.rng_ctx, out, len) != 0)
    {
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return 0;
}

/* ---- 非阻塞 BIO ---- */

static int tls_send_cb(void *ctx, const unsigned char *buf, size_t len)
{
    net_tls_t *tls = (net_tls_t *)ctx;
    int rc;

    if ((tls == NULL) || (buf == NULL) || (len == 0u))
    {
        return TLS_ERR_BIO;
    }

    if (tls->tx_state == 0u)
    {
        if (len > sizeof(tls->tx_buf))
        {
            return TLS_ERR_BIO;
        }
        memcpy(tls->tx_buf, buf, len);
        tls->tx_len = (uint16_t)len;
        tls->tx_state = 1u;
    }
    else if (len != (size_t)tls->tx_len)
    {
        /* 记录尚未发完时 mbedtls 不应更换缓冲内容。 */
        return TLS_ERR_BIO;
    }

    if (tls->tx_state == 1u)
    {
        if (tls->cfg.tx == NULL)
        {
            tls->tx_state = 0u;
            return TLS_ERR_BIO;
        }
        rc = tls->cfg.tx(tls->cfg.io, tls->tx_buf, (size_t)tls->tx_len);
        if (rc == NET_TLS_IO_BUSY)
        {
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        }
        if (rc != 0)
        {
            tls->tx_state = 0u;
            return TLS_ERR_BIO;
        }
        tls->tx_state = 2u;
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }

    if (tls->tx_state == 2u)
    {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    if (tls->tx_state == 3u)
    {
        tls->tx_state = 0u;
        return (int)len;
    }
    /* tx_state == 4：失败 */
    tls->tx_state = 0u;
    return TLS_ERR_BIO;
}

static int tls_recv_cb(void *ctx, unsigned char *buf, size_t len)
{
    net_tls_t *tls = (net_tls_t *)ctx;
    size_t n = 0u;
    size_t i;

    if ((tls == NULL) || (buf == NULL) || (len == 0u))
    {
        return TLS_ERR_BIO;
    }
    if (tls->rx_count == 0u)
    {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    n = (len < (size_t)tls->rx_count) ? len : (size_t)tls->rx_count;
    for (i = 0u; i < n; i++)
    {
        buf[i] = tls->rx_buf[tls->rx_tail];
        tls->rx_tail = (uint16_t)((tls->rx_tail + 1u) % NET_TLS_RX_BUF_SIZE);
    }
    tls->rx_count = (uint16_t)(tls->rx_count - n);
    return (int)n;
}

/* ---- 对外接口 ---- */

static void tls_reset_objects(net_tls_t *tls)
{
    if (tls->ssl_inited != 0u)
    {
        mbedtls_ssl_free(&tls->ssl);
        tls->ssl_inited = 0u;
    }
    if (tls->conf_inited != 0u)
    {
        mbedtls_ssl_config_free(&tls->conf);
        tls->conf_inited = 0u;
    }
    if (tls->cert_inited != 0u)
    {
        mbedtls_x509_crt_free(&tls->ca);
        mbedtls_x509_crt_free(&tls->own_cert);
        mbedtls_pk_free(&tls->own_key);
        tls->cert_inited = 0u;
    }
}

int net_tls_init(net_tls_t *tls, const net_tls_cfg_t *cfg)
{
    size_t ca_len;
    size_t cert_len;
    size_t key_len;
    int rc;

    if ((tls == NULL) || (cfg == NULL) || (cfg->ca_pem == NULL) ||
        (cfg->cert_pem == NULL) || (cfg->key_pem == NULL) ||
        (cfg->server_name == NULL) || (cfg->server_name[0] == '\0') ||
        (cfg->tx == NULL) || (cfg->rng == NULL) || (cfg->time_now == NULL))
    {
        return NET_TLS_ERR_ARG;
    }

    net_tls_mem_init();
    memset(tls, 0, sizeof(*tls));
    tls->cfg = *cfg;
    if (tls->cfg.handshake_timeout_ms == 0u)
    {
        tls->cfg.handshake_timeout_ms = NET_TLS_DEFAULT_HANDSHAKE_TIMEOUT_MS;
    }
    tls->state = NET_TLS_IDLE;

    s_active = tls;
    (void)mbedtls_platform_set_time(tls_platform_time);
    (void)mbedtls_platform_set_exit(tls_platform_exit);
    if (s_psa_inited == 0u)
    {
        if (psa_crypto_init() != PSA_SUCCESS)
        {
            s_active = NULL;
            return NET_TLS_ERR_HANDSHAKE;
        }
        s_psa_inited = 1u;
    }

    mbedtls_ssl_init(&tls->ssl);
    tls->ssl_inited = 1u;
    mbedtls_ssl_config_init(&tls->conf);
    tls->conf_inited = 1u;
    mbedtls_x509_crt_init(&tls->ca);
    mbedtls_x509_crt_init(&tls->own_cert);
    mbedtls_pk_init(&tls->own_key);
    tls->cert_inited = 1u;

    ca_len = pem_len(cfg->ca_pem, cfg->ca_pem_len);
    cert_len = pem_len(cfg->cert_pem, cfg->cert_pem_len);
    key_len = pem_len(cfg->key_pem, cfg->key_pem_len);

    if ((mbedtls_x509_crt_parse(&tls->ca, (const unsigned char *)cfg->ca_pem, ca_len) != 0) ||
        (mbedtls_x509_crt_parse(&tls->own_cert, (const unsigned char *)cfg->cert_pem, cert_len) != 0))
    {
        tls->last_error = NET_TLS_ERR_CERT;
        tls_reset_objects(tls);
        s_active = NULL;
        return NET_TLS_ERR_CERT;
    }
    if (mbedtls_pk_parse_key(&tls->own_key, (const unsigned char *)cfg->key_pem, key_len,
                             NULL, 0, tls_rng_cb, tls) != 0)
    {
        tls->last_error = NET_TLS_ERR_CERT;
        tls_reset_objects(tls);
        s_active = NULL;
        return NET_TLS_ERR_CERT;
    }

    rc = mbedtls_ssl_config_defaults(&tls->conf, MBEDTLS_SSL_IS_CLIENT,
                                     MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0)
    {
        tls->last_error = NET_TLS_ERR_HANDSHAKE;
        tls_reset_objects(tls);
        s_active = NULL;
        return NET_TLS_ERR_HANDSHAKE;
    }

    /* 只允许 TLS 1.3（禁止降级），只允许纯临时 ECDHE，证书校验强制 REQUIRED。 */
    mbedtls_ssl_conf_min_tls_version(&tls->conf, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_max_tls_version(&tls->conf, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_tls13_key_exchange_modes(&tls->conf,
                                              MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL);
    mbedtls_ssl_conf_ciphersuites(&tls->conf, s_ciphersuites);
    mbedtls_ssl_conf_authmode(&tls->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_rng(&tls->conf, tls_rng_cb, tls);
    mbedtls_ssl_conf_ca_chain(&tls->conf, &tls->ca, NULL);
    if (mbedtls_ssl_conf_own_cert(&tls->conf, &tls->own_cert, &tls->own_key) != 0)
    {
        tls->last_error = NET_TLS_ERR_CERT;
        tls_reset_objects(tls);
        s_active = NULL;
        return NET_TLS_ERR_CERT;
    }

    rc = mbedtls_ssl_setup(&tls->ssl, &tls->conf);
    if (rc != 0)
    {
        tls->last_error = NET_TLS_ERR_HANDSHAKE;
        tls_reset_objects(tls);
        s_active = NULL;
        return NET_TLS_ERR_HANDSHAKE;
    }
    if (mbedtls_ssl_set_hostname(&tls->ssl, cfg->server_name) != 0)
    {
        tls->last_error = NET_TLS_ERR_ARG;
        tls_reset_objects(tls);
        s_active = NULL;
        return NET_TLS_ERR_ARG;
    }
    mbedtls_ssl_set_bio(&tls->ssl, tls, tls_send_cb, tls_recv_cb, NULL);

    tls->state = NET_TLS_HANDSHAKING;
    tls->last_error = 0;
    return 0;
}

int net_tls_feed(net_tls_t *tls, const uint8_t *data, size_t len)
{
    size_t i;
    size_t accepted = 0u;

    if ((tls == NULL) || (data == NULL) || (len == 0u))
    {
        return NET_TLS_ERR_ARG;
    }
    if ((tls->state == NET_TLS_CLOSED) || (tls->state == NET_TLS_ERROR))
    {
        return NET_TLS_ERR_STATE;
    }
    for (i = 0u; i < len; i++)
    {
        if (tls->rx_count >= NET_TLS_RX_BUF_SIZE)
        {
            tls->last_error = NET_TLS_ERR_OVERFLOW;
            tls->state = NET_TLS_ERROR;
            return NET_TLS_ERR_OVERFLOW;
        }
        tls->rx_buf[tls->rx_head] = data[i];
        tls->rx_head = (uint16_t)((tls->rx_head + 1u) % NET_TLS_RX_BUF_SIZE);
        tls->rx_count = (uint16_t)(tls->rx_count + 1u);
        accepted++;
    }
    return (int)accepted;
}

void net_tls_on_tx_done(net_tls_t *tls, int ok)
{
    if (tls == NULL)
    {
        return;
    }
    if (tls->tx_state == 2u)
    {
        tls->tx_state = (ok != 0) ? 3u : 4u;
    }
}

int net_tls_loop(net_tls_t *tls, uint32_t now_ms)
{
    int rc;
    uint32_t timeout_ms;

    if (tls == NULL)
    {
        return NET_TLS_ERROR;
    }
    if (tls->state != NET_TLS_HANDSHAKING)
    {
        return tls->state;
    }

    /* 握手前/中必须保持可信时间；否则拒绝继续（证书有效期不可跳过）。 */
    if ((tls->cfg.time_now == NULL) || (tls->cfg.time_now(tls->cfg.time_ctx) == 0u))
    {
        tls->last_error = NET_TLS_ERR_TIME;
        tls->state = NET_TLS_ERROR;
        return tls->state;
    }

    if (tls->handshake_timer_started == 0u)
    {
        tls->handshake_timer_started = 1u;
        tls->handshake_started_ms = now_ms;
    }
    timeout_ms = tls->cfg.handshake_timeout_ms;
    if ((uint32_t)(now_ms - tls->handshake_started_ms) >= timeout_ms)
    {
        tls->last_error = NET_TLS_ERR_TIMEOUT;
        tls->state = NET_TLS_ERROR;
        return tls->state;
    }

    rc = mbedtls_ssl_handshake(&tls->ssl);
    if (rc == 0)
    {
        tls->verify_flags = mbedtls_ssl_get_verify_result(&tls->ssl);
        if (tls->verify_flags != 0u)
        {
            tls->last_error = NET_TLS_ERR_HANDSHAKE;
            tls->state = NET_TLS_ERROR;
            return tls->state;
        }
        tls->state = NET_TLS_ESTABLISHED;
        return tls->state;
    }
    if ((rc == MBEDTLS_ERR_SSL_WANT_READ) || (rc == MBEDTLS_ERR_SSL_WANT_WRITE))
    {
        return tls->state;
    }
    tls->last_error = (rc < 0) ? rc : NET_TLS_ERR_HANDSHAKE;
    tls->state = NET_TLS_ERROR;
    return tls->state;
}

int net_tls_read(net_tls_t *tls, uint8_t *out, size_t cap)
{
    int rc;

    if ((tls == NULL) || (out == NULL) || (cap == 0u))
    {
        return NET_TLS_ERR_ARG;
    }
    if (tls->state != NET_TLS_ESTABLISHED)
    {
        return (tls->state == NET_TLS_CLOSED) ? NET_TLS_ERR_CLOSED : NET_TLS_ERR_STATE;
    }
    rc = mbedtls_ssl_read(&tls->ssl, out, cap);
    if (rc > 0)
    {
        return rc;
    }
    if ((rc == MBEDTLS_ERR_SSL_WANT_READ) || (rc == MBEDTLS_ERR_SSL_WANT_WRITE))
    {
        return 0;
    }
    if ((rc == 0) || (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY))
    {
        tls->state = NET_TLS_CLOSED;
        tls->last_error = NET_TLS_ERR_CLOSED;
        return NET_TLS_ERR_CLOSED;
    }
    tls->last_error = rc;
    tls->state = NET_TLS_ERROR;
    return NET_TLS_ERR_IO;
}

int net_tls_write(net_tls_t *tls, const uint8_t *data, size_t len)
{
    int rc;

    if ((tls == NULL) || (data == NULL) || (len == 0u))
    {
        return NET_TLS_ERR_ARG;
    }
    if (tls->state != NET_TLS_ESTABLISHED)
    {
        return (tls->state == NET_TLS_CLOSED) ? NET_TLS_ERR_CLOSED : NET_TLS_ERR_STATE;
    }
    rc = mbedtls_ssl_write(&tls->ssl, data, len);
    if (rc >= 0)
    {
        return rc;
    }
    if ((rc == MBEDTLS_ERR_SSL_WANT_READ) || (rc == MBEDTLS_ERR_SSL_WANT_WRITE))
    {
        return 0;
    }
    tls->last_error = rc;
    tls->state = NET_TLS_ERROR;
    return NET_TLS_ERR_IO;
}

int net_tls_state(const net_tls_t *tls)
{
    return (tls != NULL) ? tls->state : NET_TLS_ERROR;
}

int net_tls_last_error(const net_tls_t *tls)
{
    return (tls != NULL) ? tls->last_error : NET_TLS_ERR_ARG;
}

void net_tls_close(net_tls_t *tls)
{
    if (tls == NULL)
    {
        return;
    }
    if ((tls->ssl_inited != 0u) && (tls->state == NET_TLS_ESTABLISHED))
    {
        (void)mbedtls_ssl_close_notify(&tls->ssl);
    }
    tls_reset_objects(tls);
    tls->state = NET_TLS_CLOSED;
    if (s_active == tls)
    {
        s_active = NULL;
    }
}

void net_tls_pool_usage(size_t *cur, size_t *max)
{
    size_t cur_used = 0u;
    size_t cur_blocks = 0u;
    size_t max_used = 0u;
    size_t max_blocks = 0u;

    if (s_mem_inited == 0u)
    {
        if (cur != NULL) { *cur = 0u; }
        if (max != NULL) { *max = 0u; }
        return;
    }
    mbedtls_memory_buffer_alloc_cur_get(&cur_used, &cur_blocks);
    mbedtls_memory_buffer_alloc_max_get(&max_used, &max_blocks);
    if (cur != NULL) { *cur = cur_used; }
    if (max != NULL) { *max = max_used; }
}

#endif /* LOCK_INTEG || NET_HOST_TEST */
