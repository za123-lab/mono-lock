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

/* 诊断构建下各 TLS_ERR_BIO 分支的原因编号（docs/44 §3.1/§3.2）。 */
#define TLS_BIO_REASON_ARG_SEND     1  /* send 参数非法：tls/buf 空或 len=0 */
#define TLS_BIO_REASON_SEND_TOO_BIG 2  /* 首次发送长度超过 tx_buf(2048) */
#define TLS_BIO_REASON_LEN_CHANGED  3  /* 在途期间请求长度变化 */
#define TLS_BIO_REASON_TX_NULL      4  /* cfg.tx 为空 */
#define TLS_BIO_REASON_TX_ERR       5  /* cfg.tx 返回非 0/非 BUSY */
#define TLS_BIO_REASON_TX_FAILED    6  /* 异步发送结算为失败（tx_state==4） */
#define TLS_BIO_REASON_ARG_RECV     7  /* recv 参数非法 */
#define TLS_BIO_REASON_HS_FATAL     100 /* mbedtls_ssl_handshake 致命 rc */
#define TLS_BIO_REASON_VERIFY       101 /* 证书校验标志非 0 */
#define TLS_BIO_REASON_NO_TIME      102 /* 无可信时间 */
#define TLS_BIO_REASON_TIMEOUT      103 /* 握手超时 */
#define TLS_BIO_REASON_FEED_OVF     104 /* 接收环溢出 */
#define TLS_BIO_REASON_READ_ERR     105 /* net_tls_read 致命错误 */
#define TLS_BIO_REASON_WRITE_ERR    106 /* net_tls_write 致命错误 */
#define TLS_BIO_REASON_ARG_FEED     107 /* net_tls_feed 参数非法 */

static uint8_t s_pool[NET_TLS_POOL_BYTES];
static uint8_t s_mem_inited;
static uint8_t s_psa_inited;
static net_tls_t *s_active;

#ifdef NET_TLS_DIAG
extern uint32_t net_tls_diag_tick(void);
extern void net_link_diag_ring(const char *line);

/* 诊断构建：把 tag+十进制耗时写入 RAM 环形记录（仅数字，不含载荷）。 */
static void tls_diag_tag_u32(const char *tag, uint32_t v)
{
    char b[40];
    size_t p = 0u;
    char t[10];
    size_t n = 0u;

    while ((*tag != '\0') && ((p + 1u) < sizeof(b)))
    {
        b[p++] = *tag++;
    }
    if (v == 0u)
    {
        t[n++] = '0';
    }
    while (v > 0u)
    {
        t[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while ((n > 0u) && ((p + 1u) < sizeof(b)))
    {
        b[p++] = t[--n];
    }
    b[p] = '\0';
    net_link_diag_ring(b);
}

static struct
{
    net_tls_diag_t cur;
    net_tls_diag_t prev;
    uint32_t       seq;       /* 已产生快照数（打印去重用） */
    uint32_t       next_conn; /* 连接编号分配器 */
    int32_t        io_rc;     /* 板端传输层最近一次原始返回 */
    int32_t        last_tx_ok;/* 最近一次异步发送结果（0/1，-1 未定） */
    uint8_t        cur_valid; /* 当前连接是否已记录首个异常 */
} s_diag;

void net_tls_diag_note_io(int rc)
{
    s_diag.io_rc = (int32_t)rc;
}

void net_tls_diag_note_tx(int ok)
{
    s_diag.last_tx_ok = (ok != 0) ? 1 : 0;
}

void net_tls_diag_peek(net_tls_diag_t *cur, net_tls_diag_t *prev, uint32_t *seq)
{
    if (cur != NULL) { *cur = s_diag.cur; }
    if (prev != NULL) { *prev = s_diag.prev; }
    if (seq != NULL) { *seq = s_diag.seq; }
}

/* 回调内只写数字：每连接仅记录首个异常，并把上一轮有效快照挪到 prev。 */
static void tls_diag_record(net_tls_t *tls, int reason, int rc, int hs_rc)
{
    net_tls_diag_t *d;

    if (s_diag.cur_valid != 0u)
    {
        return;
    }
    if ((s_diag.seq != 0u) && (s_diag.cur.conn != 0u))
    {
        s_diag.prev = s_diag.cur;
    }
    d = &s_diag.cur;
    memset(d, 0, sizeof(*d));
    d->conn = (tls != NULL) ? tls->diag_conn : s_diag.next_conn;
    d->now_ms = (tls != NULL) ? tls->diag_now_ms : 0u;
    d->rc = (int32_t)rc;
    d->hs_rc = (int32_t)hs_rc;
    d->io_rc = s_diag.io_rc;
    d->reason = (int8_t)reason;
    d->phase = (tls != NULL) ? (uint8_t)tls->ssl.private_state : 0u;
    d->tx_state = (tls != NULL) ? tls->tx_state : 0u;
    d->last_tx_ok = (s_diag.last_tx_ok < 0) ? 0xFFu : (uint8_t)s_diag.last_tx_ok;
    d->req_len = (tls != NULL) ? tls->diag_req_len : 0u;
    d->tx_len = (tls != NULL) ? tls->tx_len : 0u;
    d->rx_count = (tls != NULL) ? tls->rx_count : 0u;
    d->rx_fed = (tls != NULL) ? tls->diag_rx_fed : 0u;
    d->tx_ok = (tls != NULL) ? tls->diag_tx_ok : 0u;
    s_diag.cur_valid = 1u;
    s_diag.seq++;
}
#else
#define tls_diag_record(tls, reason, rc, hs_rc) ((void)0)
#endif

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
        tls_diag_record(tls, TLS_BIO_REASON_ARG_SEND, TLS_ERR_BIO, 0);
        return TLS_ERR_BIO;
    }

#ifdef NET_TLS_DIAG
    tls->diag_req_len = (len > 0xFFFFu) ? 0xFFFFu : (uint16_t)len;
#endif
    if (tls->tx_state == 0u)
    {
        if (len > sizeof(tls->tx_buf))
        {
            tls_diag_record(tls, TLS_BIO_REASON_SEND_TOO_BIG, TLS_ERR_BIO, 0);
            return TLS_ERR_BIO;
        }
        memcpy(tls->tx_buf, buf, len);
        tls->tx_len = (uint16_t)len;
        tls->tx_state = 1u;
    }
    else if (len != (size_t)tls->tx_len)
    {
        /* 记录尚未发完时 mbedtls 不应更换缓冲内容。 */
        tls_diag_record(tls, TLS_BIO_REASON_LEN_CHANGED, TLS_ERR_BIO, 0);
        return TLS_ERR_BIO;
    }

    if (tls->tx_state == 1u)
    {
        if (tls->cfg.tx == NULL)
        {
            tls->tx_state = 0u;
            tls_diag_record(tls, TLS_BIO_REASON_TX_NULL, TLS_ERR_BIO, 0);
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
            tls_diag_record(tls, TLS_BIO_REASON_TX_ERR, TLS_ERR_BIO, 0);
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
    tls_diag_record(tls, TLS_BIO_REASON_TX_FAILED, TLS_ERR_BIO, 0);
    return TLS_ERR_BIO;
}

static int tls_recv_cb(void *ctx, unsigned char *buf, size_t len)
{
    net_tls_t *tls = (net_tls_t *)ctx;
    size_t n = 0u;
    size_t i;

    if ((tls == NULL) || (buf == NULL) || (len == 0u))
    {
        tls_diag_record(tls, TLS_BIO_REASON_ARG_RECV, TLS_ERR_BIO, 0);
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
#ifdef NET_TLS_DIAG
    uint32_t dg_prev;
#endif

    if ((tls == NULL) || (cfg == NULL) || (cfg->ca_pem == NULL) ||
        (cfg->cert_pem == NULL) || (cfg->key_pem == NULL) ||
        (cfg->server_name == NULL) || (cfg->server_name[0] == '\0') ||
        (cfg->tx == NULL) || (cfg->rng == NULL) || (cfg->time_now == NULL))
    {
        return NET_TLS_ERR_ARG;
    }

    net_tls_mem_init();
    memset(tls, 0, sizeof(*tls));
#ifdef NET_TLS_DIAG
    dg_prev = net_tls_diag_tick();
    s_diag.cur_valid = 0u;
    s_diag.next_conn++;
    tls->diag_conn = s_diag.next_conn;
    s_diag.io_rc = 0;
    s_diag.last_tx_ok = -1;
#endif
    tls->cfg = *cfg;
    if (tls->cfg.handshake_timeout_ms == 0u)
    {
        tls->cfg.handshake_timeout_ms = NET_TLS_DEFAULT_HANDSHAKE_TIMEOUT_MS;
    }
    tls->state = NET_TLS_IDLE;
    if (cfg->mono_ms != NULL)
    {
        /* 握手计时从 init 入口（≈TCP 建链、网关开始等待的时刻）起算，与网关计时点对齐。 */
        tls->handshake_timer_started = 1u;
        tls->handshake_started_ms = cfg->mono_ms(cfg->mono_ctx);
    }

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
#ifdef NET_TLS_DIAG
    {
        uint32_t dg_n = net_tls_diag_tick();
        tls_diag_tag_u32(">IP:", dg_n - dg_prev); /* mem/PSA 初始化耗时 */
        dg_prev = dg_n;
    }
#endif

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
#ifdef NET_TLS_DIAG
    {
        uint32_t dg_n = net_tls_diag_tick();
        tls_diag_tag_u32(">IC:", dg_n - dg_prev); /* CA+证书解析耗时 */
        dg_prev = dg_n;
    }
#endif
    if (mbedtls_pk_parse_key(&tls->own_key, (const unsigned char *)cfg->key_pem, key_len,
                             NULL, 0, tls_rng_cb, tls) != 0)
    {
        tls->last_error = NET_TLS_ERR_CERT;
        tls_reset_objects(tls);
        s_active = NULL;
        return NET_TLS_ERR_CERT;
    }
#ifdef NET_TLS_DIAG
    {
        uint32_t dg_n = net_tls_diag_tick();
        tls_diag_tag_u32(">IK:", dg_n - dg_prev); /* 私钥解析耗时 */
        dg_prev = dg_n;
    }
#endif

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
#ifdef NET_TLS_DIAG
    {
        uint32_t dg_n = net_tls_diag_tick();
        tls_diag_tag_u32(">IS:", dg_n - dg_prev); /* config/ssl_setup 耗时 */
        dg_prev = dg_n;
    }
#endif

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
        tls_diag_record(tls, TLS_BIO_REASON_ARG_FEED, NET_TLS_ERR_ARG, 0);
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
            tls_diag_record(tls, TLS_BIO_REASON_FEED_OVF, NET_TLS_ERR_OVERFLOW, 0);
            return NET_TLS_ERR_OVERFLOW;
        }
        tls->rx_buf[tls->rx_head] = data[i];
        tls->rx_head = (uint16_t)((tls->rx_head + 1u) % NET_TLS_RX_BUF_SIZE);
        tls->rx_count = (uint16_t)(tls->rx_count + 1u);
        accepted++;
    }
#ifdef NET_TLS_DIAG
    tls->diag_rx_fed += (uint32_t)accepted;
#endif
    return (int)accepted;
}

void net_tls_on_tx_done(net_tls_t *tls, int ok)
{
    if (tls == NULL)
    {
        return;
    }
#ifdef NET_TLS_DIAG
    net_tls_diag_note_tx(ok);
#endif
    if (tls->tx_state == 2u)
    {
        tls->tx_state = (ok != 0) ? 3u : 4u;
#ifdef NET_TLS_DIAG
        if (ok != 0)
        {
            tls->diag_tx_ok++;
        }
#endif
    }
}

static uint32_t tls_mono_now(const net_tls_t *tls, uint32_t fallback)
{
    if ((tls->cfg.mono_ms != NULL))
    {
        return tls->cfg.mono_ms(tls->cfg.mono_ctx);
    }
    return fallback;
}

int net_tls_loop(net_tls_t *tls, uint32_t now_ms)
{
    int rc;
    uint32_t timeout_ms;
    uint32_t tnow;
    uint32_t tnow2;

    if (tls == NULL)
    {
        return NET_TLS_ERROR;
    }
#ifdef NET_TLS_DIAG
    tls->diag_now_ms = now_ms;
#endif
    if (tls->state != NET_TLS_HANDSHAKING)
    {
        return tls->state;
    }

    /* 握手前/中必须保持可信时间；否则拒绝继续（证书有效期不可跳过）。 */
    if ((tls->cfg.time_now == NULL) || (tls->cfg.time_now(tls->cfg.time_ctx) == 0u))
    {
        tls->last_error = NET_TLS_ERR_TIME;
        tls->state = NET_TLS_ERROR;
        tls_diag_record(tls, TLS_BIO_REASON_NO_TIME, NET_TLS_ERR_TIME, 0);
        return tls->state;
    }

    tnow = tls_mono_now(tls, now_ms);
    if (tls->handshake_timer_started == 0u)
    {
        tls->handshake_timer_started = 1u;
        tls->handshake_started_ms = tnow;
    }
    timeout_ms = tls->cfg.handshake_timeout_ms;
    if ((uint32_t)(tnow - tls->handshake_started_ms) >= timeout_ms)
    {
        tls->last_error = NET_TLS_ERR_TIMEOUT;
        tls->state = NET_TLS_ERROR;
        tls_diag_record(tls, TLS_BIO_REASON_TIMEOUT, NET_TLS_ERR_TIMEOUT, 0);
        return tls->state;
    }

#ifdef NET_TLS_DIAG
    {
        uint32_t dg_h0 = net_tls_diag_tick();
        rc = mbedtls_ssl_handshake(&tls->ssl);
        {
            uint32_t dg_d = net_tls_diag_tick() - dg_h0;
            if (dg_d >= 5u)
            {
                tls_diag_tag_u32(">HS:", dg_d); /* 单次握手调用真实耗时 */
            }
        }
    }
#else
    rc = mbedtls_ssl_handshake(&tls->ssl);
#endif
    /* 长耗时握手调用返回后按真实时间复核期限：超时不得进入已认证状态。 */
    tnow2 = tls_mono_now(tls, tnow);
    if ((rc == 0) && ((uint32_t)(tnow2 - tls->handshake_started_ms) >= timeout_ms))
    {
        tls->last_error = NET_TLS_ERR_TIMEOUT;
        tls->state = NET_TLS_ERROR;
        tls_diag_record(tls, TLS_BIO_REASON_TIMEOUT, NET_TLS_ERR_TIMEOUT, rc);
        return tls->state;
    }
    if (rc == 0)
    {
        tls->verify_flags = mbedtls_ssl_get_verify_result(&tls->ssl);
        if (tls->verify_flags != 0u)
        {
            tls->last_error = NET_TLS_ERR_HANDSHAKE;
            tls->state = NET_TLS_ERROR;
            tls_diag_record(tls, TLS_BIO_REASON_VERIFY, NET_TLS_ERR_HANDSHAKE, 0);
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
    tls_diag_record(tls, TLS_BIO_REASON_HS_FATAL, tls->last_error, rc);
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
    tls_diag_record(tls, TLS_BIO_REASON_READ_ERR, rc, 0);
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
    tls_diag_record(tls, TLS_BIO_REASON_WRITE_ERR, rc, 0);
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
