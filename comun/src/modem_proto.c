/* Tramas del protocolo módem <-> host. GPL-3.0-or-later. */
#include "modem_proto.h"
#include <string.h>

size_t mp_cobs_encode(const uint8_t *in, size_t len, uint8_t *out)
{
    size_t o = 1, code_pos = 0;
    uint8_t code = 1;
    for (size_t i = 0; i < len; i++) {
        if (in[i] == 0) {
            out[code_pos] = code;
            code_pos = o++;
            code = 1;
        } else {
            out[o++] = in[i];
            if (++code == 0xFF) {
                out[code_pos] = code;
                code_pos = o++;
                code = 1;
            }
        }
    }
    out[code_pos] = code;
    return o;
}

size_t mp_cobs_decode(const uint8_t *in, size_t len, uint8_t *out)
{
    size_t i = 0, o = 0;
    while (i < len) {
        uint8_t code = in[i++];
        if (code == 0 || i + code - 1 > len)
            return 0;
        for (uint8_t k = 1; k < code; k++)
            out[o++] = in[i++];
        if (code != 0xFF && i < len)
            out[o++] = 0;
    }
    return o;
}

uint16_t mp_crc16(const uint8_t *p, size_t len)
{
    uint16_t crc = 0xFFFF;
    while (len--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

size_t mp_frame_build(uint8_t type, uint8_t seq, const uint8_t *payload, size_t len, uint8_t *out)
{
    uint8_t raw[MP_MAX_RAW];
    if (len > MP_MAX_PAYLOAD)
        return 0;
    raw[0] = type;
    raw[1] = seq;
    if (len)
        memcpy(raw + 2, payload, len);
    mp_put16(raw + 2 + len, mp_crc16(raw, 2 + len));
    size_t n = mp_cobs_encode(raw, 4 + len, out);
    out[n++] = 0;
    return n;
}

void mp_reader_init(mp_reader_t *r)
{
    memset(r, 0, sizeof(*r));
}

int mp_reader_push(mp_reader_t *r, uint8_t byte, uint8_t *type, uint8_t *seq, const uint8_t **payload, size_t *len)
{
    if (byte != 0) {
        if (r->n < sizeof(r->buf))
            r->buf[r->n++] = byte;
        else
            r->n = sizeof(r->buf) + 1; /* desbordada: se descarta al llegar el 0x00 */
        return 0;
    }
    size_t n = r->n;
    r->n = 0;
    if (n == 0)
        return 0;
    if (n > sizeof(r->buf)) {
        r->bad++;
        return 0;
    }
    size_t m = mp_cobs_decode(r->buf, n, r->raw);
    if (m < 4 || mp_get16(r->raw + m - 2) != mp_crc16(r->raw, m - 2)) {
        r->bad++;
        return 0;
    }
    *type = r->raw[0];
    *seq = r->raw[1];
    *payload = r->raw + 2;
    *len = m - 4;
    return 1;
}

void mp_config_pack(const mp_config_t *c, uint8_t out[MP_CONFIG_LEN])
{
    mp_put32(out, c->freq_hz);
    mp_put32(out + 4, c->bw_hz);
    out[8] = c->sf;
    out[9] = c->cr;
    out[10] = c->sync_word;
    mp_put16(out + 11, c->preamble);
    out[13] = (uint8_t)c->power_dbm;
}

void mp_config_unpack(const uint8_t in[MP_CONFIG_LEN], mp_config_t *c)
{
    c->freq_hz = mp_get32(in);
    c->bw_hz = mp_get32(in + 4);
    c->sf = in[8];
    c->cr = in[9];
    c->sync_word = in[10];
    c->preamble = mp_get16(in + 11);
    c->power_dbm = (int8_t)in[13];
}

void mp_status_pack(const mp_status_t *s, uint8_t out[MP_STATUS_LEN])
{
    mp_put32(out, s->uptime_s);
    mp_put32(out + 4, s->tx_air_hour_ms);
    mp_put32(out + 8, s->tx_limit_hour_ms);
    mp_put32(out + 12, s->rx_ok);
    mp_put32(out + 16, s->rx_crc_err);
    mp_put32(out + 20, s->tx_ok);
    out[24] = s->queue;
    mp_put16(out + 25, s->batt_mv);
}

void mp_status_unpack(const uint8_t in[MP_STATUS_LEN], mp_status_t *s)
{
    s->uptime_s = mp_get32(in);
    s->tx_air_hour_ms = mp_get32(in + 4);
    s->tx_limit_hour_ms = mp_get32(in + 8);
    s->rx_ok = mp_get32(in + 12);
    s->rx_crc_err = mp_get32(in + 16);
    s->tx_ok = mp_get32(in + 20);
    s->queue = in[24];
    s->batt_mv = mp_get16(in + 25);
}
