/*
 * ESP-01 STA 自动联网 + 网关 TCP 建链状态机（v0.4.0 / N1）。
 * 纯 C、非阻塞；不打印/不缓存口令副本；不发送 v6 明文业务帧。
 */
#include <string.h>
#include "net_esp_sta.h"

#define NET_ESP_AT_TIMEOUT_MS       1500u
#define NET_ESP_CIFSR_TIMEOUT_MS    2000u
#define NET_ESP_CWJAP_TIMEOUT_MS    15000u
#define NET_ESP_CIPSTART_TIMEOUT_MS 5000u

static void sta_on_cmd_done(void *ctx, esp_cmd_id_t cmd, esp_cmd_res_t res)
{
    net_esp_sta_t *sta = (net_esp_sta_t *)ctx;
    if (sta == NULL)
    {
        return;
    }
    if (cmd == ESP_CMD_CIPSEND)
    {
        if (sta->cb.on_tx_done != NULL)
        {
            sta->cb.on_tx_done(sta->cb.user, (res == ESP_RES_OK) ? 1 : 0);
        }
        return;
    }
    /* 保留 waiting，由 loop 消费 cmd_done 后再推进，避免重复发送同一步命令。 */
    sta->cmd_done = 1u;
    sta->last_res = res;
}

static void sta_on_urc(void *ctx, esp_urc_t urc)
{
    net_esp_sta_t *sta = (net_esp_sta_t *)ctx;
    if (sta == NULL)
    {
        return;
    }
    if ((urc == ESP_URC_TCP_CLOSED) || (urc == ESP_URC_WIFI_DISCONNECT))
    {
        sta->link_lost = 1u;
    }
}

static void sta_on_line(void *ctx, const char *line)
{
    net_esp_sta_t *sta = (net_esp_sta_t *)ctx;
    if ((sta != NULL) && (sta->cb.on_line != NULL))
    {
        sta->cb.on_line(sta->cb.user, line);
    }
}

static size_t sta_on_rx(void *ctx, const uint8_t *data, size_t len)
{
    net_esp_sta_t *sta = (net_esp_sta_t *)ctx;
    if ((sta == NULL) || (data == NULL) || (len == 0u))
    {
        return 0u;
    }
    if (sta->cb.on_rx == NULL)
    {
        return 0u;
    }
    return sta->cb.on_rx(sta->cb.user, data, len);
}

static int sta_write(void *ctx, const uint8_t *data, size_t len)
{
    net_esp_sta_t *sta = (net_esp_sta_t *)ctx;
    if ((sta == NULL) || (sta->cb.write == NULL))
    {
        return -1;
    }
    return sta->cb.write(sta->cb.user, data, len);
}

static void set_state(net_esp_sta_t *sta, net_esp_sta_state_t state)
{
    if (sta->state != state)
    {
        sta->state = state;
        if (sta->cb.on_state != NULL)
        {
            sta->cb.on_state(sta->cb.user, state);
        }
    }
}

static int cfg_valid(const net_esp_sta_cfg_t *cfg)
{
    size_t n;

    if ((cfg == NULL) || (cfg->gateway_host == NULL))
    {
        return 0;
    }
    if (cfg->use_esp_cred != 0u)
    {
        /* 凭据仅存 ESP Flash：不下发 CWJAP，ssid/password 允许 NULL 或 ""，仅要求不超长。 */
        n = (cfg->ssid != NULL) ? strlen(cfg->ssid) : 0u;
        if (n > 31u)
        {
            return 0;
        }
        n = (cfg->password != NULL) ? strlen(cfg->password) : 0u;
        if (n > 64u)
        {
            return 0;
        }
    }
    else
    {
        if ((cfg->ssid == NULL) || (cfg->password == NULL))
        {
            return 0;
        }
        n = strlen(cfg->ssid);
        if ((n == 0u) || (n > 31u))
        {
            return 0;
        }
        n = strlen(cfg->password);
        if ((n != 0u) && ((n < 8u) || (n > 64u)))
        {
            return 0;
        }
    }
    n = strlen(cfg->gateway_host);
    if ((n == 0u) || (n > 63u))
    {
        return 0;
    }
    if (cfg->gateway_port == 0u)
    {
        return 0;
    }
    if ((cfg->retry_min_ms < 1000u) || (cfg->retry_max_ms < cfg->retry_min_ms))
    {
        return 0;
    }
    return 1;
}

static int has_ip(const net_esp_sta_t *sta)
{
    return (sta->esp.sta_ip[0] != '\0') && (strcmp(sta->esp.sta_ip, "0.0.0.0") != 0);
}

static void notify_ip(net_esp_sta_t *sta)
{
    if ((sta->cb.on_ip != NULL) && has_ip(sta))
    {
        sta->cb.on_ip(sta->cb.user, sta->esp.sta_ip);
    }
}

static void schedule_backoff(net_esp_sta_t *sta, uint32_t now_ms)
{
    uint32_t delay = sta->retry_ms;

    if (delay < sta->cfg.retry_min_ms)
    {
        delay = sta->cfg.retry_min_ms;
    }
    if (delay > sta->cfg.retry_max_ms)
    {
        delay = sta->cfg.retry_max_ms;
    }
    if ((sta->state == NET_ESP_STA_ONLINE) && (sta->cb.on_tcp != NULL))
    {
        sta->cb.on_tcp(sta->cb.user, 0);
    }
    sta->next_retry_ms = now_ms + delay;
    if (sta->retry_ms <= (sta->cfg.retry_max_ms / 2u))
    {
        sta->retry_ms *= 2u;
    }
    else
    {
        sta->retry_ms = sta->cfg.retry_max_ms;
    }
    if (sta->retry_ms > sta->cfg.retry_max_ms)
    {
        sta->retry_ms = sta->cfg.retry_max_ms;
    }
    sta->step = 0u;
    sta->waiting = 0u;
    sta->cmd_done = 0u;
    sta->link_lost = 0u;
    esp_at_abort_cmd(&sta->esp);
    esp_at_reset_parser(&sta->esp);
    set_state(sta, NET_ESP_STA_BACKOFF);
}

/*
 * ESP 自身凭据模式（配网后）：ESP 已 CWAUTOCONN 自动入网，STA 尚未拿到 IP 时按 retry_min_ms
 * 周期回到 PROBING 重新 CIFSR，绝不发送 CWJAP（STM32 无路由器口令），也不把未拿到 IP 当成功。
 */
static void wait_esp_join(net_esp_sta_t *sta, uint32_t now_ms)
{
    uint32_t delay = (sta->cfg.retry_min_ms != 0u) ? sta->cfg.retry_min_ms : 1000u;

    sta->next_retry_ms = now_ms + delay;
    sta->step = 0u;
    sta->waiting = 0u;
    sta->cmd_done = 0u;
    sta->link_lost = 0u;
    esp_at_abort_cmd(&sta->esp);
    esp_at_reset_parser(&sta->esp);
    if ((sta->state == NET_ESP_STA_ONLINE) && (sta->cb.on_tcp != NULL))
    {
        sta->cb.on_tcp(sta->cb.user, 0);
    }
    set_state(sta, NET_ESP_STA_BACKOFF);
}

static void fail(net_esp_sta_t *sta, uint32_t now_ms)
{
    schedule_backoff(sta, now_ms);
}

static void start_step(net_esp_sta_t *sta, uint32_t now_ms)
{
    esp_err_t err = ESP_OK;

    switch (sta->state)
    {
    case NET_ESP_STA_PROBING:
        if (sta->step == 0u)
        {
            err = esp_at_cmd_at(&sta->esp, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        else if (sta->step == 1u)
        {
            err = esp_at_cmd_ate0(&sta->esp, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        else
        {
            err = esp_at_cmd_gmr(&sta->esp, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        break;

    case NET_ESP_STA_CONFIGURING:
        if (sta->step == 0u)
        {
            err = esp_at_cmd_cwmode_sta(&sta->esp, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        else if (sta->step == 1u)
        {
            /* 先清掉 MCU 单独复位后 ESP 残留的旧 TCP 连接：实板 AT 1.5.4.1 在已有连接时
             * 对 AT+CIPMUX=0 回 "link is builded" + ERROR，所以 CIPCLOSE 必须在 CIPMUX 之前。 */
            err = esp_at_cmd_cipclose(&sta->esp, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        else if (sta->step == 2u)
        {
            /* 用 CIPSTATUS 确认“确实没有连接”后才放行（空连接时 CIPCLOSE 只回通用 ERROR）。 */
            err = esp_at_cmd_cipstatus(&sta->esp, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        else if (sta->step == 3u)
        {
            err = esp_at_cmd_cipmux_single(&sta->esp, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        else if (sta->step == 4u)
        {
            err = esp_at_cmd_cipmode(&sta->esp, 0, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        else
        {
            err = esp_at_cmd_cipdinfo_off(&sta->esp, now_ms, NET_ESP_AT_TIMEOUT_MS);
        }
        break;

    case NET_ESP_STA_CHECKING_IP:
    case NET_ESP_STA_GETTING_IP:
        err = esp_at_cmd_cifsr(&sta->esp, now_ms, NET_ESP_CIFSR_TIMEOUT_MS);
        break;

    case NET_ESP_STA_JOINING:
        err = esp_at_cmd_cwjap(&sta->esp, sta->cfg.ssid, sta->cfg.password,
                               now_ms, NET_ESP_CWJAP_TIMEOUT_MS);
        break;

    case NET_ESP_STA_TCP:
        err = esp_at_cmd_cipstart_tcp(&sta->esp, sta->cfg.gateway_host, sta->cfg.gateway_port,
                                      now_ms, NET_ESP_CIPSTART_TIMEOUT_MS);
        break;

    default:
        err = ESP_ERR_STATE;
        break;
    }

    if (err != ESP_OK)
    {
        fail(sta, now_ms);
        return;
    }
    sta->waiting = 1u;
    sta->cmd_done = 0u;
}

static void on_step_ok(net_esp_sta_t *sta, uint32_t now_ms)
{
    switch (sta->state)
    {
    case NET_ESP_STA_PROBING:
        if (sta->step < 2u)
        {
            sta->step++;
            start_step(sta, now_ms);
        }
        else
        {
            sta->state = NET_ESP_STA_CONFIGURING;
            sta->step = 0u;
            start_step(sta, now_ms);
        }
        break;

    case NET_ESP_STA_CONFIGURING:
        if (sta->step == 2u)
        {
            /* 只认明确的无连接状态：2=已获 IP 无连接、4=断开、5=未连 AP；3=仍有连接/未知一律判失败退避。 */
            int st = esp_at_get_cip_status(&sta->esp);
            if ((st != 2) && (st != 4) && (st != 5))
            {
                fail(sta, now_ms);
                return;
            }
        }
        if (sta->step < 5u)
        {
            sta->step++;
            start_step(sta, now_ms);
        }
        else
        {
            sta->state = NET_ESP_STA_CHECKING_IP;
            sta->step = 0u;
            start_step(sta, now_ms);
        }
        break;

    case NET_ESP_STA_CHECKING_IP:
        if (has_ip(sta))
        {
            notify_ip(sta);
            sta->state = NET_ESP_STA_TCP;
            sta->step = 0u;
            start_step(sta, now_ms);
        }
        else if (sta->cfg.use_esp_cred != 0u)
        {
            /* 凭据在 ESP Flash：等待 ESP 自身自动入网，不进入 JOINING、不下发 CWJAP。 */
            wait_esp_join(sta, now_ms);
        }
        else if (sta->grace_left > 0u)
        {
            /* 换网后断电重启：先给 ESP Flash 已存凭据自动入网的机会，用完宽限再回退本地 CWJAP。 */
            sta->grace_left--;
            wait_esp_join(sta, now_ms);
        }
        else
        {
            sta->state = NET_ESP_STA_JOINING;
            sta->step = 0u;
            start_step(sta, now_ms);
        }
        break;

    case NET_ESP_STA_JOINING:
        if (sta->cfg.use_esp_cred != 0u)
        {
            /* 防御性：ESP 凭据模式不得发送 CWJAP。 */
            wait_esp_join(sta, now_ms);
            break;
        }
        sta->state = NET_ESP_STA_GETTING_IP;
        sta->step = 0u;
        start_step(sta, now_ms);
        break;

    case NET_ESP_STA_GETTING_IP:
        if (has_ip(sta))
        {
            notify_ip(sta);
            sta->state = NET_ESP_STA_TCP;
            sta->step = 0u;
            start_step(sta, now_ms);
        }
        else
        {
            fail(sta, now_ms);
        }
        break;

    case NET_ESP_STA_TCP:
        sta->retry_ms = sta->cfg.retry_min_ms;
        sta->link_lost = 0u; /* 新连接已建立：清掉 CIPCLOSE 阶段旧连接 CLOSED 的残留标记 */
        if (sta->cb.on_tcp != NULL)
        {
            sta->cb.on_tcp(sta->cb.user, 1);
        }
        set_state(sta, NET_ESP_STA_ONLINE);
        break;

    default:
        fail(sta, now_ms);
        break;
    }
}

int net_esp_sta_init(net_esp_sta_t *sta, const net_esp_sta_cfg_t *cfg, const net_esp_sta_cb_t *cb)
{
    esp_at_io_t io;

    if ((sta == NULL) || (cb == NULL) || (cb->write == NULL) || !cfg_valid(cfg))
    {
        return -1;
    }
    memset(sta, 0, sizeof(*sta));
    sta->cfg = *cfg;
    sta->cb = *cb;
    sta->state = NET_ESP_STA_PROBING;
    sta->retry_ms = cfg->retry_min_ms;
    sta->grace_left = (cfg->use_esp_cred != 0u) ? 0u : cfg->esp_grace_retries;

    memset(&io, 0, sizeof(io));
    io.write = sta_write;
    io.on_rx_data = sta_on_rx;
    io.on_cmd_done = sta_on_cmd_done;
    io.on_urc = sta_on_urc;
    io.on_line = sta_on_line;
    if (esp_at_init(&sta->esp, &io, sta) != ESP_OK)
    {
        return -1;
    }
    return 0;
}

void net_esp_sta_feed(net_esp_sta_t *sta, const uint8_t *data, size_t len, uint32_t now_ms)
{
    if ((sta == NULL) || (data == NULL) || (len == 0u))
    {
        return;
    }
    esp_at_feed(&sta->esp, data, len, now_ms);
}

void net_esp_sta_loop(net_esp_sta_t *sta, uint32_t now_ms)
{
    if ((sta == NULL) || (sta->state == NET_ESP_STA_IDLE) || (sta->state == NET_ESP_STA_ERROR))
    {
        return;
    }

    esp_at_tick(&sta->esp, now_ms);

    if (sta->state == NET_ESP_STA_BACKOFF)
    {
        if ((int32_t)(now_ms - sta->next_retry_ms) < 0)
        {
            return;
        }
        sta->state = NET_ESP_STA_PROBING;
        sta->step = 0u;
        sta->waiting = 0u;
        sta->cmd_done = 0u;
        sta->link_lost = 0u;
        set_state(sta, NET_ESP_STA_PROBING);
        start_step(sta, now_ms);
        return;
    }

    if (sta->state == NET_ESP_STA_ONLINE)
    {
        if (sta->link_lost != 0u)
        {
            schedule_backoff(sta, now_ms);
        }
        return;
    }

    if (sta->waiting != 0u)
    {
        if (sta->cmd_done == 0u)
        {
            return;
        }
        sta->cmd_done = 0u;
        sta->waiting = 0u;
        if (sta->last_res != ESP_RES_OK)
        {
            if ((sta->state == NET_ESP_STA_CONFIGURING) && (sta->step == 1u) &&
                (sta->last_res == ESP_RES_ERROR))
            {
                /* 实板采集：空连接时 AT+CIPCLOSE 只回通用 ERROR，转 CIPSTATUS 确认无连接后再放行。 */
                sta->step = 2u;
                start_step(sta, now_ms);
                return;
            }
            fail(sta, now_ms);
        }
        else
        {
            on_step_ok(sta, now_ms);
        }
        return;
    }

    start_step(sta, now_ms);
}

net_esp_sta_state_t net_esp_sta_state(const net_esp_sta_t *sta)
{
    return (sta != NULL) ? sta->state : NET_ESP_STA_IDLE;
}

const char *net_esp_sta_ip(const net_esp_sta_t *sta)
{
    if ((sta == NULL) || !has_ip(sta))
    {
        return "";
    }
    return sta->esp.sta_ip;
}

int net_esp_sta_send(net_esp_sta_t *sta, const uint8_t *data, size_t len,
                     uint32_t now_ms, uint32_t timeout_ms)
{
    if ((sta == NULL) || (data == NULL) || (len == 0u) || (sta->state != NET_ESP_STA_ONLINE))
    {
        return -1;
    }
    if (sta->esp.tcp_connected == 0u)
    {
        return -1;
    }
    if (esp_at_cmd_cipsend(&sta->esp, data, len, now_ms, timeout_ms) != ESP_OK)
    {
        return -1;
    }
    return 0;
}

void net_esp_sta_stop(net_esp_sta_t *sta, uint32_t now_ms)
{
    (void)now_ms;
    if (sta == NULL)
    {
        return;
    }
    esp_at_abort_cmd(&sta->esp);
    esp_at_reset_parser(&sta->esp);
    if ((sta->state == NET_ESP_STA_ONLINE) && (sta->cb.on_tcp != NULL))
    {
        sta->cb.on_tcp(sta->cb.user, 0);
    }
    sta->step = 0u;
    sta->waiting = 0u;
    sta->cmd_done = 0u;
    sta->link_lost = 0u;
    set_state(sta, NET_ESP_STA_IDLE);
}
