/*
 * wifi_setup_store.c —— AT24C02 A/B 双槽网关配置存储实现。说明见 wifi_setup_store.h。
 */
#include <string.h>
#include "wifi_setup_store.h"

uint16_t wifi_setup_store_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFu;
    size_t i;
    uint8_t b;

    if (data == NULL)
    {
        return 0u;
    }
    for (i = 0u; i < len; i++)
    {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (b = 0u; b < 8u; b++)
        {
            if ((crc & 0x8000u) != 0u)
            {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            }
            else
            {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

static uint32_t rd_u32(const uint8_t *p)
{
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

static void encode_rec(uint8_t out[WIFI_SETUP_SLOT_SIZE], uint8_t flags, uint32_t seq,
                       const uint8_t ipv4[4], uint16_t port, uint8_t netcfg)
{
    uint16_t crc;

    memset(out, 0, WIFI_SETUP_SLOT_SIZE);
    out[0] = WIFI_SETUP_REC_MAGIC0;
    out[1] = WIFI_SETUP_REC_MAGIC1;
    out[2] = WIFI_SETUP_REC_VERSION;
    out[3] = flags;
    out[4] = (uint8_t)(seq & 0xFFu);
    out[5] = (uint8_t)((seq >> 8) & 0xFFu);
    out[6] = (uint8_t)((seq >> 16) & 0xFFu);
    out[7] = (uint8_t)((seq >> 24) & 0xFFu);
    out[8] = ipv4[0];
    out[9] = ipv4[1];
    out[10] = ipv4[2];
    out[11] = ipv4[3];
    out[12] = (uint8_t)(port & 0xFFu);
    out[13] = (uint8_t)((port >> 8) & 0xFFu);
    out[14] = (netcfg != 0u) ? 1u : 0u;
    out[15] = 0u;
    /* CRC 只覆盖固定字段区 [4..29]，不含魔数/版本/提交标记 [0..3]：
       这样“最后单字节提交有效标记”不会改变 CRC，且 mag/version 由解码独立校验。 */
    crc = wifi_setup_store_crc16(&out[4], WIFI_SETUP_SLOT_SIZE - 4u - 2u);
    out[WIFI_SETUP_SLOT_SIZE - 2u] = (uint8_t)(crc & 0xFFu);
    out[WIFI_SETUP_SLOT_SIZE - 1u] = (uint8_t)((crc >> 8) & 0xFFu);
}

/* 校验并解码一条原始记录；flag_require_valid!=0 时必须含 VALID 位（load 用）。 */
static int decode_rec(const uint8_t in[WIFI_SETUP_SLOT_SIZE], wifi_setup_cfg_rec_t *out,
                      int flag_require_valid)
{
    uint16_t crc_stored;
    uint16_t crc_calc;
    uint16_t port;

    if ((in[0] != WIFI_SETUP_REC_MAGIC0) || (in[1] != WIFI_SETUP_REC_MAGIC1))
    {
        return 0;
    }
    if (in[2] != WIFI_SETUP_REC_VERSION)
    {
        return 0;
    }
    if (flag_require_valid && ((in[3] & WIFI_SETUP_REC_FLAG_VALID) == 0u))
    {
        return 0;
    }
    crc_stored = rd_u16(&in[WIFI_SETUP_SLOT_SIZE - 2u]);
    crc_calc = wifi_setup_store_crc16(&in[4], WIFI_SETUP_SLOT_SIZE - 4u - 2u);
    if (crc_stored != crc_calc)
    {
        return 0;
    }
    port = rd_u16(&in[12]);
    if (port == 0u)
    {
        return 0;
    }
    if (out != NULL)
    {
        out->seq = rd_u32(&in[4]);
        out->ipv4[0] = in[8];
        out->ipv4[1] = in[9];
        out->ipv4[2] = in[10];
        out->ipv4[3] = in[11];
        out->port = port;
        /* network_configured 以专用字节 [14] 为准（提交前即已写入，便于写后读回校验）；
            flags bit1 仅作冗余标识。 */
        out->network_configured = (in[14] != 0u) ? 1u : 0u;
    }
    return 1;
}

int wifi_setup_store_init(wifi_setup_store_t *st, const at24c02_bus_t *bus, void *ctx, uint8_t confirmed)
{
    if ((st == NULL) || (bus == NULL) || (bus->read == NULL) || (bus->write == NULL))
    {
        return WIFI_SETUP_STORE_ERR_ARG;
    }
    st->bus = bus;
    st->ctx = ctx;
    st->confirmed = (confirmed != 0u) ? 1u : 0u;
    return WIFI_SETUP_STORE_OK;
}

void wifi_setup_store_set_confirmed(wifi_setup_store_t *st, uint8_t confirmed)
{
    if (st != NULL)
    {
        st->confirmed = (confirmed != 0u) ? 1u : 0u;
    }
}

static int read_slot(wifi_setup_store_t *st, uint8_t addr, uint8_t out[WIFI_SETUP_SLOT_SIZE])
{
    if (at24c02_read(st->bus, st->ctx, addr, out, WIFI_SETUP_SLOT_SIZE) != 0)
    {
        return WIFI_SETUP_STORE_ERR_IO;
    }
    return WIFI_SETUP_STORE_OK;
}

/* 读取两槽，返回各自有效性，并挑选 seq 最新的有效槽。 */
static int read_and_pick(wifi_setup_store_t *st, uint8_t rawA[WIFI_SETUP_SLOT_SIZE],
                         uint8_t rawB[WIFI_SETUP_SLOT_SIZE],
                         wifi_setup_cfg_rec_t *recA, wifi_setup_cfg_rec_t *recB,
                         int *validA, int *validB, int *best_is_b)
{
    int rc;

    rc = read_slot(st, WIFI_SETUP_SLOT_A_ADDR, rawA);
    if (rc != WIFI_SETUP_STORE_OK)
    {
        return rc;
    }
    rc = read_slot(st, WIFI_SETUP_SLOT_B_ADDR, rawB);
    if (rc != WIFI_SETUP_STORE_OK)
    {
        return rc;
    }
    *validA = decode_rec(rawA, recA, 1);
    *validB = decode_rec(rawB, recB, 1);
    if (best_is_b != NULL)
    {
        if ((*validA != 0) && (*validB != 0))
        {
            /* seq 回绕安全：B 比 A 新 ⟺ (int32)(seqB - seqA) > 0 */
            *best_is_b = ((int32_t)(recB->seq - recA->seq) > 0) ? 1 : 0;
        }
        else
        {
            *best_is_b = (*validB != 0) ? 1 : 0;
        }
    }
    return WIFI_SETUP_STORE_OK;
}

int wifi_setup_store_load(wifi_setup_store_t *st, wifi_setup_cfg_rec_t *out)
{
    uint8_t rawA[WIFI_SETUP_SLOT_SIZE];
    uint8_t rawB[WIFI_SETUP_SLOT_SIZE];
    wifi_setup_cfg_rec_t recA;
    wifi_setup_cfg_rec_t recB;
    int validA = 0;
    int validB = 0;
    int best_is_b = 0;
    int rc;

    if ((st == NULL) || (out == NULL))
    {
        return WIFI_SETUP_STORE_ERR_ARG;
    }
    if (st->confirmed == 0u)
    {
        return WIFI_SETUP_STORE_ERR_NOT_CONFIRMED;
    }
    rc = read_and_pick(st, rawA, rawB, &recA, &recB, &validA, &validB, &best_is_b);
    if (rc != WIFI_SETUP_STORE_OK)
    {
        return rc;
    }
    if ((validA == 0) && (validB == 0))
    {
        return WIFI_SETUP_STORE_ERR_EMPTY;
    }
    *out = (best_is_b != 0) ? recB : recA;
    return WIFI_SETUP_STORE_OK;
}

int wifi_setup_store_save(wifi_setup_store_t *st, const uint8_t ipv4[4], uint16_t port,
                          uint8_t network_configured, uint32_t *out_seq)
{
    uint8_t rawA[WIFI_SETUP_SLOT_SIZE];
    uint8_t rawB[WIFI_SETUP_SLOT_SIZE];
    uint8_t rec_buf[WIFI_SETUP_SLOT_SIZE];
    uint8_t readback[WIFI_SETUP_SLOT_SIZE];
    wifi_setup_cfg_rec_t recA;
    wifi_setup_cfg_rec_t recB;
    wifi_setup_cfg_rec_t cur;
    int validA = 0;
    int validB = 0;
    int best_is_b = 0;
    int have_prev = 0;
    uint32_t new_seq = 1u;
    uint8_t target_addr;
    uint8_t netcfg = (network_configured != 0u) ? 1u : 0u;
    uint8_t flags_commit;
    uint8_t zero = 0u;
    int rc;

    if ((st == NULL) || (ipv4 == NULL))
    {
        return WIFI_SETUP_STORE_ERR_ARG;
    }
    if (port == 0u)
    {
        return WIFI_SETUP_STORE_ERR_ARG;
    }
    if (st->confirmed == 0u)
    {
        return WIFI_SETUP_STORE_ERR_NOT_CONFIRMED;
    }

    rc = read_and_pick(st, rawA, rawB, &recA, &recB, &validA, &validB, &best_is_b);
    if (rc != WIFI_SETUP_STORE_OK)
    {
        return rc;
    }
    if ((validA != 0) && (validB != 0))
    {
        cur = (best_is_b != 0) ? recB : recA;
        have_prev = 1;
        target_addr = (best_is_b != 0) ? WIFI_SETUP_SLOT_A_ADDR : WIFI_SETUP_SLOT_B_ADDR;
    }
    else if (validA != 0)
    {
        cur = recA;
        have_prev = 1;
        target_addr = WIFI_SETUP_SLOT_B_ADDR;
    }
    else if (validB != 0)
    {
        cur = recB;
        have_prev = 1;
        target_addr = WIFI_SETUP_SLOT_A_ADDR;
    }
    else
    {
        target_addr = WIFI_SETUP_SLOT_A_ADDR;
    }
    new_seq = (have_prev != 0) ? (cur.seq + 1u) : 1u;

    /* 1) 先置无效：单字节写 flags=0，避免中途掉电产生半新半旧的“有效”槽 */
    if (at24c02_write(st->bus, st->ctx, (uint8_t)(target_addr + 3u), &zero, 1u) != 0)
    {
        return WIFI_SETUP_STORE_ERR_IO;
    }
    /* 2) 写入整记录（flags 暂为 0，未提交） */
    encode_rec(rec_buf, 0u, new_seq, ipv4, port, netcfg);
    if (at24c02_write(st->bus, st->ctx, target_addr, rec_buf, WIFI_SETUP_SLOT_SIZE) != 0)
    {
        return WIFI_SETUP_STORE_ERR_IO;
    }
    /* 3) 读回校验（flags 仍为 0，用不要求 VALID 的解码确认其余字段与 CRC 一致） */
    if (at24c02_read(st->bus, st->ctx, target_addr, readback, WIFI_SETUP_SLOT_SIZE) != 0)
    {
        return WIFI_SETUP_STORE_ERR_IO;
    }
    {
        wifi_setup_cfg_rec_t chk;
        if (decode_rec(readback, &chk, 0) == 0)
        {
            return WIFI_SETUP_STORE_ERR_VERIFY;
        }
        if ((chk.seq != new_seq) || (chk.port != port) ||
            (chk.ipv4[0] != ipv4[0]) || (chk.ipv4[1] != ipv4[1]) ||
            (chk.ipv4[2] != ipv4[2]) || (chk.ipv4[3] != ipv4[3]) ||
            (chk.network_configured != netcfg))
        {
            return WIFI_SETUP_STORE_ERR_VERIFY;
        }
    }
    /* 4) 最后单字节提交有效标记 */
    flags_commit = (uint8_t)(WIFI_SETUP_REC_FLAG_VALID | (netcfg != 0u ? WIFI_SETUP_REC_FLAG_NETCFG : 0u));
    if (at24c02_write(st->bus, st->ctx, (uint8_t)(target_addr + 3u), &flags_commit, 1u) != 0)
    {
        return WIFI_SETUP_STORE_ERR_IO;
    }
    if (out_seq != NULL)
    {
        *out_seq = new_seq;
    }
    return WIFI_SETUP_STORE_OK;
}
