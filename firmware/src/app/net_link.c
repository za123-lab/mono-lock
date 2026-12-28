#ifdef LOCK_INTEG
/*
 * net_link.c — 01 独占 ESP-01 桥接层（LOCK_INTEG 构建；与 M2_ESP 互斥）。
 * 详见 net_link.h 与 docs/39 §3.1/§3.3、docs/38 §3。
 * 默认构建为空翻译单元，不引用 USART3/rtos_admin 符号（零回归）。
 */
#include <string.h>

#include "net_link.h"
#include "net_link_cfg.h"
#include "bsp_usart3.h"
#include "rtos_admin.h"

#if defined(M2_ESP) && defined(LOCK_INTEG)
#error "M2_ESP and LOCK_INTEG both own USART3; enable only one"
#endif

#ifndef NET_LINK_HOST_TEST
#include "stm32f4xx_hal.h"
#include "board_pins.h"
#include "FreeRTOS.h"
#include "task.h"
#ifdef NET_TLS_DIAG
#include "h1_io.h"
#endif
#endif

#define NET_LINK_RX_CHUNK          128u
#define NET_LINK_TX_TIMEOUT_MS     3000u
#define NET_LINK_KEY_DEBOUNCE_MS   20u
#define NET_LINK_KEY_LONG_MS       5000u

volatile uint32_t g_net_link_rx_bytes;
volatile uint32_t g_net_link_feed_bytes;
volatile uint32_t g_net_link_rx_to_tls;
volatile uint32_t g_net_link_rx_unbound;
volatile uint32_t g_net_link_tcp_tx_accept;
volatile uint32_t g_net_link_tcp_tx_deny;
volatile uint32_t g_net_link_tcp_tx_ok;
volatile uint32_t g_net_link_tcp_tx_fail;
volatile uint32_t g_net_link_tcp_up_count;
volatile uint32_t g_net_link_tcp_down_count;
volatile uint32_t g_net_link_sta_err;
volatile uint32_t g_net_link_upper_clear;

static net_esp_sta_t s_sta;
static net_esp_sta_cb_t s_cb;
static net_esp_sta_cfg_t s_cfg;
static net_link_tls_t s_tls;
static char s_ssid[32];
static char s_pwd[65];
static char s_host[64];
static uint8_t s_cfg_valid;
static uint8_t s_bsp_ready;
static uint8_t s_started;
static uint8_t s_prov_active;
static uint8_t s_tcp_up;
static uint8_t s_tcp_pending_up;
static uint8_t s_upper_up; /* 1=已向上层 TLS 通知 on_tcp(1)，断连只回报一次 0 */
static uint32_t s_last_now;
static uint8_t s_rx_chunk[NET_LINK_RX_CHUNK];

/* KEY3 去抖/长按状态（07 调用 net_link_prov_key_poll） */
static uint8_t s_key_raw;
static uint8_t s_key_stable;
static uint32_t s_key_raw_ms;
static uint32_t s_key_down_ms;
static uint8_t s_key_fired;

#ifdef NET_LINK_HOST_TEST
static int s_host_key3;
static int s_host_led;
#endif

/* ---- 保留接口：TLS 未实现前仅清零/撤销会话，不伪造 TLS ---- */
static void net_link_clear_upper(void)
{
    g_net_link_upper_clear++;
    /* 撤销设备侧管理授权，并置“取消待处理”由 Input 任务取消未完成录入（第 41 轮修复）。 */
    rtos_admin_session_close(0u);
    if (s_upper_up != 0u)
    {
        s_upper_up = 0u;
        if (s_tls.on_tcp != NULL)
        {
            s_tls.on_tcp(s_tls.user, 0);
        }
    }
}

static int net_link_bsp_write(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    if ((data == NULL) || (len == 0u))
    {
        return 0;
    }
    if (s_prov_active != 0u)
    {
        return -1;
    }
    return bsp_usart3_send(data, (uint32_t)len, 0u);
}

static void net_link_on_tcp(void *user, int connected)
{
    (void)user;
    if (connected != 0)
    {
        /* net_esp_sta 在 set_state(ONLINE) 之前回调；推迟到下一拍确认 ONLINE 再通知上层。 */
        if (s_tcp_up == 0u)
        {
            s_tcp_pending_up = 1u;
        }
        return;
    }

    s_tcp_pending_up = 0u;
    if (s_tcp_up != 0u)
    {
        s_tcp_up = 0u;
        g_net_link_tcp_down_count++;
    }
    net_link_clear_upper();
}

static void net_link_on_state(void *user, net_esp_sta_state_t state)
{
    (void)user;
    if ((s_tcp_up != 0u) && (state != NET_ESP_STA_ONLINE))
    {
        s_tcp_up = 0u;
        s_tcp_pending_up = 0u;
        g_net_link_tcp_down_count++;
        net_link_clear_upper();
    }
    if (s_tls.on_state != NULL)
    {
        s_tls.on_state(s_tls.user, state);
    }
}

static void net_link_on_ip(void *user, const char *ip)
{
    (void)user;
    (void)ip; /* 需要时由上层调用 net_link_ip() 读取，不在此打印。 */
}

#ifdef NET_TLS_DIAG
#ifndef NET_LINK_HOST_TEST
static uint8_t s_diag_unstick_done;

/* 诊断构建：仅首次启动时向 USART3 冲掉 ESP 可能残留的 CIPSEND 数据态（一次性）。 */
static void net_link_diag_unstick_esp(void)
{
    uint8_t fl[64];
    uint32_t k;
    uint32_t guard;

    if (s_diag_unstick_done != 0u)
    {
        return;
    }
    s_diag_unstick_done = 1u;
    for (k = 0u; k < sizeof(fl); k++)
    {
        fl[k] = (uint8_t)'A';
    }
    for (k = 0u; k < 16u; k++)
    {
        guard = 0u;
        while ((bsp_usart3_tx_busy() != 0) && (guard < 4000000u)) { guard++; }
        (void)bsp_usart3_send(fl, (uint32_t)sizeof(fl), 1000u);
    }
    guard = 0u;
    while ((bsp_usart3_tx_busy() != 0) && (guard < 4000000u)) { guard++; }
    (void)bsp_usart3_send((const uint8_t *)"\r\nAT\r\n", 6u, 1000u);
    guard = 0u;
    while ((bsp_usart3_tx_busy() != 0) && (guard < 4000000u)) { guard++; }
}

/* 诊断构建：ESP 响应行 RAM 环形记录（供 J-Link 读取，避免与心跳抢 UART1 TX）。 */
#define NET_DIAG_LINE_SLOTS 40u
#define NET_DIAG_LINE_LEN   44u
char g_net_diag_lines[NET_DIAG_LINE_SLOTS][NET_DIAG_LINE_LEN];
volatile uint32_t g_net_diag_line_wr;

void net_link_diag_ring(const char *line)
{
    uint32_t slot = g_net_diag_line_wr % NET_DIAG_LINE_SLOTS;
    size_t i = 0u;

    memset(g_net_diag_lines[slot], 0, NET_DIAG_LINE_LEN);
    while ((line[i] != '\0') && (i < (NET_DIAG_LINE_LEN - 1u)))
    {
        g_net_diag_lines[slot][i] = line[i];
        i++;
    }
    g_net_diag_lines[slot][i] = '\0';
    g_net_diag_line_wr++;
}

/* esp_at.c 的诊断命令终态记录（cmd 编号，res 值），用于和响应行对齐。 */
void esp_at_diag_res(esp_cmd_id_t cmd, esp_cmd_res_t res)
{
    char b[24];
    size_t p = 0u;
    uint32_t v;

    b[p++] = '>';
    b[p++] = 'C';
    b[p++] = (char)('0' + (((int)cmd / 10) % 10));
    b[p++] = (char)('0' + ((int)cmd % 10));
    b[p++] = '=';
    v = (uint32_t)res;
    b[p++] = (char)('0' + (v % 10u));
    b[p] = '\0';
    net_link_diag_ring(b);
}

/* 诊断构建：把 ESP 原始响应行脱敏打印到调试串口（过滤命令回显/含口令的 CWJAP 行）。 */
static void net_link_on_line(void *user, const char *line)
{
    char buf[112];
    size_t p = 0u;
    size_t i = 0u;

    (void)user;
    if ((line == NULL) || (line[0] == '\0'))
    {
        return;
    }
    if ((line[0] == 'A') && (line[1] == 'T'))
    {
        return; /* AT/ATE0/CIPSEND/CWJAP 回显（可能含口令）一律不打印 */
    }
    if (strstr(line, "CWJAP") != NULL)
    {
        return;
    }
    net_link_diag_ring(line);
    buf[p++] = 'A';
    buf[p++] = 'T';
    buf[p++] = 'L';
    buf[p++] = ' ';
    while ((line[i] != '\0') && (p + 3u < sizeof(buf)))
    {
        buf[p++] = line[i++];
    }
    buf[p++] = '\r';
    buf[p++] = '\n';
    {
        uint8_t tries;
        for (tries = 0u; tries < 60u; tries++)
        {
            if (bsp_uart1_send_heartbeat((const uint8_t *)buf, (uint32_t)p) != BSP_UART1_TX_SKIPPED_BUSY)
            {
                break;
            }
            vTaskDelay(1);
        }
    }
}
#endif
#endif

static size_t net_link_on_rx(void *user, const uint8_t *data, size_t len)
{
    size_t used = 0u;

    (void)user;
    if ((data == NULL) || (len == 0u))
    {
        return 0u;
    }
    if (s_tls.on_rx == NULL)
    {
        /* TLS 适配层未接入：不解析、不落业务，明确计入丢弃（不报成功）。 */
        g_net_link_rx_unbound += (uint32_t)len;
        return 0u;
    }
    used = s_tls.on_rx(s_tls.user, data, len);
    if (used > len)
    {
        used = len;
    }
    g_net_link_rx_to_tls += (uint32_t)used;
    g_net_link_rx_unbound += (uint32_t)(len - used);
    return used;
}

static void net_link_on_tx_done(void *user, int ok)
{
    (void)user;
    if (ok != 0)
    {
        g_net_link_tcp_tx_ok++;
    }
    else
    {
        g_net_link_tcp_tx_fail++;
    }
    if (s_tls.on_tx_done != NULL)
    {
        s_tls.on_tx_done(s_tls.user, ok);
    }
}

int net_link_start(const net_esp_sta_cfg_t *cfg, const net_link_tls_t *tls)
{
    size_t ssid_len;
    size_t pwd_len;
    size_t host_len;

    if (tls != NULL)
    {
        s_tls = *tls;
    }
    else
    {
        memset(&s_tls, 0, sizeof(s_tls));
    }

    if (s_started != 0u)
    {
        net_esp_sta_stop(&s_sta, s_last_now);
        s_started = 0u;
    }
    s_prov_active = 0u;
    s_tcp_up = 0u;
    s_tcp_pending_up = 0u;
    s_upper_up = 0u;

    /* 即使配置非法也先把 USART3 初始化就绪，便于 07 配网直接使用通道。 */
    if (s_bsp_ready == 0u)
    {
        bsp_usart3_init(BSP_USART3_DEFAULT_BAUD);
        s_bsp_ready = 1u;
    }
#if defined(NET_TLS_DIAG) && !defined(NET_LINK_HOST_TEST)
    net_link_diag_unstick_esp();
#endif

    if ((cfg == NULL) || (cfg->ssid == NULL) || (cfg->password == NULL) ||
        (cfg->gateway_host == NULL) || (cfg->gateway_port == 0u))
    {
        s_cfg_valid = 0u;
        g_net_link_sta_err++;
        return -1;
    }
    ssid_len = strlen(cfg->ssid);
    pwd_len = strlen(cfg->password);
    host_len = strlen(cfg->gateway_host);
    if ((ssid_len >= sizeof(s_ssid)) || (pwd_len >= sizeof(s_pwd)) ||
        (host_len >= sizeof(s_host)))
    {
        s_cfg_valid = 0u;
        g_net_link_sta_err++;
        return -1;
    }

    memset(s_ssid, 0, sizeof(s_ssid));
    memset(s_pwd, 0, sizeof(s_pwd));
    memset(s_host, 0, sizeof(s_host));
    memcpy(s_ssid, cfg->ssid, ssid_len);
    memcpy(s_pwd, cfg->password, pwd_len);
    memcpy(s_host, cfg->gateway_host, host_len);

    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.ssid = s_ssid;
    s_cfg.password = s_pwd;
    s_cfg.gateway_host = s_host;
    s_cfg.gateway_port = cfg->gateway_port;
    s_cfg.retry_min_ms = cfg->retry_min_ms;
    s_cfg.retry_max_ms = cfg->retry_max_ms;
    s_cfg.use_esp_cred = (cfg->use_esp_cred != 0u) ? 1u : 0u;
    s_cfg.esp_grace_retries = cfg->esp_grace_retries;

    memset(&s_cb, 0, sizeof(s_cb));
    s_cb.user = &s_sta;
    s_cb.write = net_link_bsp_write;
    s_cb.on_state = net_link_on_state;
    s_cb.on_ip = net_link_on_ip;
    s_cb.on_tcp = net_link_on_tcp;
    s_cb.on_rx = net_link_on_rx;
    s_cb.on_tx_done = net_link_on_tx_done;
#if defined(NET_TLS_DIAG) && !defined(NET_LINK_HOST_TEST)
    s_cb.on_line = net_link_on_line;
#endif

    if (net_esp_sta_init(&s_sta, &s_cfg, &s_cb) != 0)
    {
        memset(s_pwd, 0, sizeof(s_pwd));
        s_cfg_valid = 0u;
        g_net_link_sta_err++;
        return -1;
    }
    s_cfg_valid = 1u;
    s_started = 1u;
    s_last_now = 0u;
    return 0;
}

void net_link_set_tls(const net_link_tls_t *tls)
{
    if (tls != NULL)
    {
        s_tls = *tls;
    }
    else
    {
        memset(&s_tls, 0, sizeof(s_tls));
    }
}

int net_link_boot(void)
{
    net_esp_sta_cfg_t cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.ssid = NET_LINK_SSID;
    cfg.password = NET_LINK_PWD;
    cfg.gateway_host = NET_LINK_HOST;
    cfg.gateway_port = (uint16_t)NET_LINK_PORT;
    cfg.retry_min_ms = (uint32_t)NET_LINK_RETRY_MIN_MS;
    cfg.retry_max_ms = (uint32_t)NET_LINK_RETRY_MAX_MS;
    return net_link_start(&cfg, NULL);
}

void net_link_loop(uint32_t now_ms)
{
    uint32_t n;

    s_last_now = now_ms;
    if (s_bsp_ready == 0u)
    {
        return;
    }
    if (s_prov_active != 0u)
    {
        /* 配网模式：07 独占 ESP/USART3，本层不消费 RX、不推进状态机。 */
        return;
    }

    bsp_usart3_service();
    for (;;)
    {
        n = bsp_usart3_read(s_rx_chunk, (uint32_t)sizeof(s_rx_chunk));
        if (n == 0u)
        {
            break;
        }
        g_net_link_rx_bytes += n;
        if (s_started != 0u)
        {
            g_net_link_feed_bytes += n;
            net_esp_sta_feed(&s_sta, s_rx_chunk, (size_t)n, now_ms);
        }
        else
        {
            g_net_link_rx_unbound += n;
        }
    }

    if (s_started == 0u)
    {
        return;
    }
    net_esp_sta_loop(&s_sta, now_ms);
    if ((s_tcp_pending_up != 0u) && (s_tcp_up == 0u) &&
        (net_esp_sta_state(&s_sta) == NET_ESP_STA_ONLINE))
    {
        s_tcp_pending_up = 0u;
        s_tcp_up = 1u;
        s_upper_up = 1u;
        g_net_link_tcp_up_count++;
        if (s_tls.on_tcp != NULL)
        {
            s_tls.on_tcp(s_tls.user, 1);
        }
    }
}

int net_link_tcp_up(void)
{
    return ((s_started != 0u) && (s_prov_active == 0u) && (s_tcp_up != 0u) &&
            (net_esp_sta_state(&s_sta) == NET_ESP_STA_ONLINE)) ? 1 : 0;
}

int net_link_tcp_send(const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    int rc;
    uint32_t now;

    if ((net_link_tcp_up() == 0) || (data == NULL) || (len == 0u) ||
        (len > BSP_USART3_TX_BUF_SIZE))
    {
        g_net_link_tcp_tx_deny++;
        return -1;
    }
    /* 提交 AT+CIPSEND 时取新鲜时基：本函数在 mbedtls 握手/初始化之后被调用，
     * 若沿用任务循环开头的 s_last_now，截止时刻可能已经过期（实板 FEXP 丢提示符）。 */
#ifndef NET_LINK_HOST_TEST
    now = (uint32_t)xTaskGetTickCount();
#else
    now = s_last_now;
#endif
    rc = net_esp_sta_send(&s_sta, data, len, now,
                          (timeout_ms != 0u) ? timeout_ms : NET_LINK_TX_TIMEOUT_MS);
    if (rc == 0)
    {
        g_net_link_tcp_tx_accept++;
    }
    else
    {
        g_net_link_tcp_tx_deny++;
    }
    return rc;
}

net_esp_sta_state_t net_link_state(void)
{
    if ((s_started == 0u) || (s_prov_active != 0u))
    {
        return NET_ESP_STA_IDLE;
    }
    return net_esp_sta_state(&s_sta);
}

const char *net_link_ip(void)
{
    if ((s_started == 0u) || (s_prov_active != 0u))
    {
        return "";
    }
    return net_esp_sta_ip(&s_sta);
}

int net_link_prov_enter(void)
{
    if (s_bsp_ready == 0u)
    {
        bsp_usart3_init(BSP_USART3_DEFAULT_BAUD);
        s_bsp_ready = 1u;
    }
    if (s_prov_active != 0u)
    {
        return 0;
    }
    if (s_started != 0u)
    {
        net_esp_sta_stop(&s_sta, s_last_now);
        s_started = 0u;
    }
    s_prov_active = 1u;
    s_tcp_up = 0u;
    s_tcp_pending_up = 0u;
    bsp_usart3_flush_rx();
    net_link_clear_upper();
    return 0;
}

int net_link_restore(void)
{
    s_prov_active = 0u;
    s_tcp_up = 0u;
    s_tcp_pending_up = 0u;
    if (s_bsp_ready == 0u)
    {
        bsp_usart3_init(BSP_USART3_DEFAULT_BAUD);
        s_bsp_ready = 1u;
    }
    bsp_usart3_flush_rx();
    net_link_clear_upper();
    if (s_cfg_valid == 0u)
    {
        s_started = 0u;
        g_net_link_sta_err++;
        return -1;
    }
    if (net_esp_sta_init(&s_sta, &s_cfg, &s_cb) != 0)
    {
        s_started = 0u;
        g_net_link_sta_err++;
        return -1;
    }
    s_started = 1u;
    return 0;
}

int net_link_prov_exit(void)
{
    return net_link_restore();
}

int net_link_prov_active(void)
{
    return (s_prov_active != 0u) ? 1 : 0;
}

/* ---- KEY3(PE4)/D1(PF9) 预留（07 使用） ---- */
void net_link_prov_gpio_init(void)
{
    s_key_raw = 0u;
    s_key_stable = 0u;
    s_key_raw_ms = 0u;
    s_key_down_ms = 0u;
    s_key_fired = 0u;
#ifndef NET_LINK_HOST_TEST
    {
        GPIO_InitTypeDef gpio;

        memset(&gpio, 0, sizeof(gpio));
        __HAL_RCC_GPIOE_CLK_ENABLE();
        __HAL_RCC_GPIOF_CLK_ENABLE();
        /* KEY3 = PE4（已核）：输入上拉，按下为低。 */
        gpio.Pin = (uint32_t)(1UL << PIN_KEY3_PIN);
        gpio.Mode = GPIO_MODE_INPUT;
        gpio.Pull = GPIO_PULLUP;
        HAL_GPIO_Init(PIN_KEY3_PORT, &gpio);
        /* D1 = PF9（已核，低有效）：先置高（灭）再配置输出，避免上电闪一下。 */
        PIN_LED0_PORT->BSRR = (uint32_t)PIN_LED0_MASK;
        gpio.Pin = (uint32_t)PIN_LED0_MASK;
        gpio.Mode = GPIO_MODE_OUTPUT_PP;
        gpio.Pull = GPIO_NOPULL;
        gpio.Speed = GPIO_SPEED_FREQ_LOW;
        HAL_GPIO_Init(PIN_LED0_PORT, &gpio);
    }
#endif
}

int net_link_prov_key3_down(void)
{
#ifdef NET_LINK_HOST_TEST
    return s_host_key3;
#else
    return (HAL_GPIO_ReadPin(PIN_KEY3_PORT, (uint16_t)(1UL << PIN_KEY3_PIN)) == GPIO_PIN_RESET)
               ? 1 : 0;
#endif
}

void net_link_prov_led(int on)
{
#ifdef NET_LINK_HOST_TEST
    s_host_led = (on != 0) ? 1 : 0;
#else
    HAL_GPIO_WritePin(PIN_LED0_PORT, (uint16_t)PIN_LED0_MASK,
                      (on != 0) ? GPIO_PIN_RESET : GPIO_PIN_SET);
#endif
}

int net_link_prov_key_poll(uint32_t now_ms)
{
    uint8_t raw = (net_link_prov_key3_down() != 0) ? 1u : 0u;

    if (raw != s_key_raw)
    {
        s_key_raw = raw;
        s_key_raw_ms = now_ms;
    }
    if ((uint32_t)(now_ms - s_key_raw_ms) >= NET_LINK_KEY_DEBOUNCE_MS)
    {
        if (s_key_stable != s_key_raw)
        {
            s_key_stable = s_key_raw;
            if (s_key_stable != 0u)
            {
                s_key_down_ms = now_ms;
            }
            s_key_fired = 0u;
        }
    }
    if ((s_key_stable != 0u) && (s_key_fired == 0u) &&
        ((uint32_t)(now_ms - s_key_down_ms) >= NET_LINK_KEY_LONG_MS))
    {
        s_key_fired = 1u;
        return 1;
    }
    return 0;
}

#ifdef NET_LINK_HOST_TEST
/* 主机测试钩子（仅 NET_LINK_HOST_TEST 编译）：模拟 KEY3 与读取 D1。 */
void net_link_host_set_key3(int down)
{
    s_host_key3 = (down != 0) ? 1 : 0;
}

int net_link_host_led(void)
{
    return s_host_led;
}
#endif

#endif /* LOCK_INTEG */
