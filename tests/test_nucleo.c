/* Pruebas del núcleo sin hardware: tramas, cifrado (vectores de una implementación independiente en Python con la
 * librería cryptography), frecuencia, y un intercambio completo con un módem simulado. GPL-3.0-or-later. */
#include "nucleo.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int fails = 0;
#define CHECK(c)                                                                 \
    do {                                                                         \
        if (!(c)) {                                                              \
            printf("FALLO %s:%d: %s\n", __FILE__, __LINE__, #c);                 \
            fails++;                                                             \
        }                                                                        \
    } while (0)

static void hex(const char *h, uint8_t *out)
{
    for (size_t i = 0; h[2 * i]; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

/* ---- módem simulado: guarda las tramas que le manda el núcleo */
static struct { uint8_t type; uint8_t p[MP_MAX_PAYLOAD]; size_t n; } sent[32];
static int nsent;
static mp_reader_t modem_rd;
static uint32_t clock_ms = 1000;
static nucleo_event_t last_ev[32];
static char last_text[256];
static int nev;

static void io_write(void *u, const uint8_t *b, size_t n)
{
    (void)u;
    for (size_t i = 0; i < n; i++) {
        uint8_t t, s;
        const uint8_t *p;
        size_t l;
        if (mp_reader_push(&modem_rd, b[i], &t, &s, &p, &l) && nsent < 32) {
            sent[nsent].type = t;
            memcpy(sent[nsent].p, p, l);
            sent[nsent].n = l;
            nsent++;
        }
    }
}
static uint32_t io_now(void *u) { (void)u; return clock_ms; }
static uint32_t io_rand(void *u) { (void)u; return 0x11111111; }
static void io_event(void *u, const nucleo_event_t *ev)
{
    (void)u;
    if (ev->type == NUCLEO_EV_TEXT)
        snprintf(last_text, sizeof(last_text), "%s", ev->u.text);
    if (nev < 32)
        last_ev[nev++] = *ev;
}
static int has_event(nucleo_ev_type_t t)
{
    for (int i = 0; i < nev; i++)
        if (last_ev[i].type == t)
            return 1;
    return 0;
}
static void modem_says(nucleo_t *n, uint8_t type, const uint8_t *p, size_t len)
{
    uint8_t w[MP_MAX_WIRE];
    size_t k = mp_frame_build(type, 0, p, len, w);
    nucleo_feed(n, w, k);
}

int main(void)
{
    /* 1. COBS + CRC */
    {
        uint8_t in[300], w[MP_MAX_WIRE];
        for (int i = 0; i < 300; i++) in[i] = (uint8_t)(i % 7 == 0 ? 0 : i);
        size_t k = mp_frame_build(0x42, 7, in, 280, w);
        mp_reader_t r;
        mp_reader_init(&r);
        int got = 0;
        for (size_t i = 0; i < k; i++) {
            uint8_t t, s; const uint8_t *p; size_t l;
            if (mp_reader_push(&r, w[i], &t, &s, &p, &l)) {
                got = 1;
                CHECK(t == 0x42 && s == 7 && l == 280 && memcmp(p, in, 280) == 0);
            }
        }
        CHECK(got);
        w[3] ^= 0x55;    /* trama corrupta: se descarta */
        got = 0;
        for (size_t i = 0; i < k; i++) {
            uint8_t t, s; const uint8_t *p; size_t l;
            got |= mp_reader_push(&r, w[i], &t, &s, &p, &l);
        }
        CHECK(!got && r.bad == 1);
        CHECK(mp_crc16((const uint8_t *)"123456789", 9) == 0x29B1);   /* CRC-16/CCITT-FALSE */
    }

    /* 2. Cifrado de canal */
    {
        nucleo_channel_t c;
        memset(&c, 0, sizeof(c));
        const uint8_t def[16] = {0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59, 0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01};
        memcpy(c.key, def, 16);
        c.keylen = 16;
        uint8_t d[8] = {0x08, 0x01, 0x12, 0x04, 'h', 'o', 'l', 'a'}, exp[8];
        hex("4cd651be1437978c", exp);
        nucleo_channel_crypt(&c, 0x12345678, 0xCAFEBABE, d, 8);
        CHECK(memcmp(d, exp, 8) == 0);
        for (int i = 0; i < 32; i++) c.key[i] = (uint8_t)i;
        c.keylen = 32;
        uint8_t x[40], e2[40];
        memset(x, 'x', 40);
        hex("949686ff02ae2a42ee3d16e8507924518d8d24ceacc9366cf787944d5b3854073d0ecaae06338a53", e2);
        nucleo_channel_crypt(&c, 0x12345678, 0xCAFEBABE, x, 40);
        CHECK(memcmp(x, e2, 40) == 0);
        CHECK(nucleo_djb2("LongFast") == 130429955u);
    }

    /* 3. Intercambio completo con el módem simulado */
    nucleo_t n;
    nucleo_io_t io = {io_write, io_now, io_rand, io_event, 0};
    nucleo_init(&n, &io);
    CHECK(n.ch[0].hash == 0x08);              /* LongFast + clave por defecto */
    nucleo_tick(&n);
    CHECK(nsent == 1 && sent[0].type == MP_HELLO);

    uint8_t info[12] = {MP_VERSION, MP_BOARD_HELTEC_V2_1, MP_CHIP_SX1276, 0x24, 0x0a, 0xc4, 0xaa, 0xbb, 0xcc, 20, 1, 0};
    modem_says(&n, MP_INFO, info, sizeof(info));
    CHECK(n.my_num == 0xc4aabbcc);
    CHECK(nsent == 2 && sent[1].type == MP_CONFIG);
    mp_config_t cfg;
    mp_config_unpack(sent[1].p, &cfg);
    CHECK(cfg.freq_hz == 869525000u && cfg.bw_hz == 250000 && cfg.sf == 11 && cfg.cr == 5);
    CHECK(cfg.sync_word == 0x2B && cfg.preamble == 16);

    uint8_t ack[10] = {MP_OK, 20, 26, 0, 100, 0, 0, 0, 0, 0};
    mp_put32(ack + 6, 360000);
    modem_says(&n, MP_CONFIG_ACK, ack, sizeof(ack));
    CHECK(has_event(NUCLEO_EV_READY));
    CHECK(nsent == 3 && sent[2].type == MP_TX);   /* NodeInfo de presentación */

    /* llega un texto "hola" de 0x12345678, difusión, hop_limit 3 */
    uint8_t rx[12 + 16 + 8];
    memset(rx, 0, sizeof(rx));
    mp_put16(rx, (uint16_t)(int16_t)-90);
    mp_put16(rx + 2, (uint16_t)(int16_t)(5 * 4));
    uint8_t *pk = rx + 12;
    mp_put32(pk, NUCLEO_BROADCAST);
    mp_put32(pk + 4, 0x12345678);
    mp_put32(pk + 8, 0xCAFEBABE);
    pk[12] = 3 | (3 << 5);
    pk[13] = 0x08;
    hex("4cd651be1437978c", pk + 16);
    nev = 0;
    modem_says(&n, MP_RX, rx, sizeof(rx));
    CHECK(has_event(NUCLEO_EV_TEXT) && strcmp(last_text, "hola") == 0);
    CHECK(nsent == 4 && sent[3].type == MP_TX);   /* se retransmite */
    if (nsent == 4) {
        const uint8_t *tx = sent[3].p;
        uint16_t base = mp_get16(tx + 2), rnd = mp_get16(tx + 4);
        const uint8_t *rp = tx + 6;
        CHECK((rp[12] & 7) == 2);                  /* hop_limit - 1 */
        CHECK(rp[15] == 0xcc);                     /* relay_node = último byte de my_num */
        CHECK(memcmp(rp + 16, pk + 16, 8) == 0);   /* la carga cifrada no se toca */
        CHECK(base == 16);                         /* CLIENT: 2 * CWmax ranuras */
        /* SNR 5: CW = 3 + (5+20)*5/30 = 7 -> 2^7 */
        CHECK(rnd == 128);
    }
    /* el mismo paquete retransmitido por otro: se cancela nuestra retransmisión */
    pk[12] = 2 | (3 << 5);
    pk[15] = 0x77;
    modem_says(&n, MP_RX, rx, sizeof(rx));
    CHECK(nsent == 5 && sent[4].type == MP_TX_CANCEL);

    /* envío de texto propio */
    uint32_t id = nucleo_send_text(&n, NUCLEO_BROADCAST, 0, "prueba", 0);
    CHECK(id != 0 && nsent == 6 && sent[5].type == MP_TX);
    if (nsent == 6) {
        uint8_t p2[64];
        size_t l = sent[5].n - 6;
        memcpy(p2, sent[5].p + 6, l);
        CHECK(mp_get32(p2 + 4) == 0xc4aabbcc && mp_get32(p2 + 8) == id && p2[13] == 0x08);
        nucleo_channel_crypt(&n.ch[0], 0xc4aabbcc, id, p2 + 16, l - 16);
        CHECK(p2[16] == 0x08 && p2[17] == 0x01 && p2[18] == 0x12 && p2[19] == 6 && memcmp(p2 + 20, "prueba", 6) == 0);
    }

    /* 4. Envío fiable (want_ack): reintentos y fallo por MAX_RETRANSMIT, como ReliableRouter */
    {
        int k0 = nsent;
        uint32_t rid = nucleo_send_text(&n, NUCLEO_BROADCAST, 0, "con ack", 1);
        CHECK(rid && nsent == k0 + 1 && (sent[k0].p[6 + 12] & 0x08));      /* bandera want_ack */
        nev = 0;
        for (int intento = 0; intento < 3; intento++) {
            int ult = nsent - 1;
            while (ult > k0 && sent[ult].type != MP_TX)
                ult--;
            uint16_t txid = mp_get16(sent[ult].p);
            uint8_t res[5];
            mp_put16(res, txid);
            res[2] = MP_TX_SENT;
            mp_put16(res + 3, 500);
            modem_says(&n, MP_TX_RESULT, res, 5);
            clock_ms += 60000;                                           /* más que getRetransmissionMsec */
            nucleo_tick(&n);
        }
        int ntx = 0;
        for (int i = k0; i < nsent; i++)
            ntx += sent[i].type == MP_TX;
        CHECK(ntx == 3);                                                 /* 3 intentos en total (difusión) */
        int fallo = 0;
        for (int i = 0; i < nev; i++)
            if (last_ev[i].type == NUCLEO_EV_ACK && last_ev[i].u.ack.request_id == rid &&
                last_ev[i].u.ack.error == NUCLEO_ERR_MAX_RETRANSMIT && last_ev[i].u.ack.local)
                fallo = 1;
        CHECK(fallo);
    }
    /* 5. ACK implícito: otro retransmite nuestro paquete -> confirmado y se cancela el reintento en cola */
    {
        uint32_t rid = nucleo_send_text(&n, NUCLEO_BROADCAST, 0, "implicito", 1);
        uint8_t raw[12 + 64];
        size_t l = sent[nsent - 1].n - 6;
        memset(raw, 0, 12);
        memcpy(raw + 12, sent[nsent - 1].p + 6, l);
        raw[12 + 12] = (uint8_t)((raw[12 + 12] & ~7) | 2);              /* hop_limit - 1 */
        raw[12 + 15] = 0x77;                                             /* lo retransmite otro */
        nev = 0;
        int k0 = nsent;
        modem_says(&n, MP_RX, raw, 12 + l);
        int ok = 0;
        for (int i = 0; i < nev; i++)
            if (last_ev[i].type == NUCLEO_EV_ACK && last_ev[i].u.ack.request_id == rid && !last_ev[i].u.ack.error &&
                last_ev[i].u.ack.local)
                ok = 1;
        CHECK(ok);
        CHECK(nsent == k0 + 1 && sent[k0].type == MP_TX_CANCEL);         /* el intento aún no había salido */
    }
    /* 6. Nos mandan un directo con want_ack: contestamos con Routing { error_reason = NONE } */
    {
        uint8_t d[8] = {0x08, 0x01, 0x12, 0x04, 'h', 'o', 'l', 'a'};
        uint8_t rx2[12 + 16 + 8];
        memset(rx2, 0, sizeof(rx2));
        uint8_t *q = rx2 + 12;
        mp_put32(q, 0xc4aabbcc);
        mp_put32(q + 4, 0x12345678);
        mp_put32(q + 8, 0x0BADF00D);
        q[12] = 3 | 0x08 | (3 << 5);
        q[13] = 0x08;
        memcpy(q + 16, d, 8);
        nucleo_channel_crypt(&n.ch[0], 0x12345678, 0x0BADF00D, q + 16, 8);
        int k0 = nsent;
        modem_says(&n, MP_RX, rx2, sizeof(rx2));
        CHECK(nsent == k0 + 1 && sent[k0].type == MP_TX);
        if (nsent == k0 + 1) {
            uint8_t a2[64];
            size_t l = sent[k0].n - 6;
            memcpy(a2, sent[k0].p + 6, l);
            CHECK(mp_get32(a2) == 0x12345678 && !(a2[12] & 0x08));
            CHECK((a2[12] & 7) == 2);                                    /* 0 saltos usados + 2 */
            uint32_t aid = mp_get32(a2 + 8);
            nucleo_channel_crypt(&n.ch[0], 0xc4aabbcc, aid, a2 + 16, l - 16);
            /* Data { portnum=5, payload={0x18,0x00}, request_id (fixed32) = 0x0BADF00D } */
            static const uint8_t esperado[] = {0x08, 0x05, 0x12, 0x02, 0x18, 0x00, 0x35, 0x0D, 0xF0, 0xAD, 0x0B};
            CHECK(l - 16 == sizeof(esperado) && memcmp(a2 + 16, esperado, sizeof(esperado)) == 0);
        }
    }
    /* 7. Un módem defectuoso manda una trama MP_RX con un paquete de más de 255 B: se ignora sin tocar
     *    nada (antes desbordaba dec[] y pkt[] en la pila; con ASan se ve el fallo) */
    {
        uint8_t big[12 + MP_MAX_LORA + 20];
        memset(big, 0, sizeof(big));
        uint8_t *q = big + 12;
        mp_put32(q, 0xFFFFFFFF);
        mp_put32(q + 4, 0x13572468);
        mp_put32(q + 8, 0x0C0FFEE0);
        q[12] = 3;
        q[13] = 0x08;
        memset(q + 16, 0x5A, sizeof(big) - 12 - 16);
        nev = 0;
        int k0 = nsent;
        modem_says(&n, MP_RX, big, sizeof(big));
        CHECK(nev == 0 && nsent == k0);
    }

    /* tiempo en el aire, LongFast (SF11, 250 kHz, 4/5, preámbulo 16), 30 bytes:
     * símbolo 8,192 ms; preámbulo (16 + 4,25) x 8,192 = 165,9 ms (Meshtastic anota 165 para LongFast);
     * carga 8 + ceil((240 - 44 + 44) / 44) x 5 = 38 símbolos = 311,3 ms -> 477 ms */
    uint32_t toa = nucleo_time_on_air_ms(11, 250000, 5, 16, 30);
    CHECK(toa >= 475 && toa <= 479);

    printf("%s (%d fallos)\n", fails ? "MAL" : "OK", fails);
    return fails ? 1 : 0;
}
