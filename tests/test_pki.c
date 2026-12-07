/* Mensajes directos con clave pública entre dos núcleos (A y B) unidos por un aire mínimo. GPL-3.0-or-later.
 * Comprueba: NodeInfo con clave, directo cifrado con PKI (canal 0 en la cabecera, 12 bytes más), ACK con prueba de
 * entrega, rechazo de directos a nodos sin clave conocida, NAK PKI_UNKNOWN_PUBKEY y clave cambiada. */
#include "nucleo.h"
#include "nucleo_cripto.h"
#include <stdio.h>
#include <string.h>

static int fallos;
#define CHECK(c) do { if (!(c)) { fallos++; printf("FALLO %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct nodo {
    nucleo_t n;
    mp_reader_t rd;
    struct { uint8_t type; uint8_t p[MP_MAX_PAYLOAD]; size_t len; } tx[16];
    int ntx;
    nucleo_event_t ev[64];
    char texto[64];
    uint8_t routing[32];   /* copia de la carga del último ROUTING (el puntero del evento sólo vale dentro) */
    size_t routing_len;
    int nev;
    uint8_t mac_last;
    struct nodo *otro;
    uint8_t ultimo_aire[MP_MAX_LORA];   /* lo último que ha transmitido, tal cual */
    size_t ultimo_len;
} nodo_t;

static uint32_t reloj = 1000;
static uint32_t semilla = 1;

static void io_write(void *u, const uint8_t *b, size_t len)
{
    nodo_t *x = (nodo_t *)u;
    for (size_t i = 0; i < len; i++) {
        uint8_t t, s;
        const uint8_t *p;
        size_t l;
        if (mp_reader_push(&x->rd, b[i], &t, &s, &p, &l) && x->ntx < 16) {
            x->tx[x->ntx].type = t;
            memcpy(x->tx[x->ntx].p, p, l);
            x->tx[x->ntx].len = l;
            x->ntx++;
        }
    }
}
static uint32_t io_now(void *u) { (void)u; return reloj; }
static uint32_t io_rand(void *u) { (void)u; semilla = semilla * 1103515245u + 12345u; return semilla; }
static void io_event(void *u, const nucleo_event_t *ev)
{
    nodo_t *x = (nodo_t *)u;
    if (ev->type == NUCLEO_EV_TEXT)
        snprintf(x->texto, sizeof(x->texto), "%s", ev->u.text);
    if (ev->type == NUCLEO_EV_PACKET && ev->pkt.portnum == PORT_ROUTING && ev->pkt.len <= sizeof(x->routing)) {
        memcpy(x->routing, ev->pkt.payload, ev->pkt.len);
        x->routing_len = ev->pkt.len;
    }
    if (x->nev < 64)
        x->ev[x->nev++] = *ev;
}

static void modem_dice(nodo_t *x, uint8_t type, const uint8_t *p, size_t len)
{
    uint8_t w[MP_MAX_WIRE];
    size_t k = mp_frame_build(type, 0, p, len, w);
    nucleo_feed(&x->n, w, k);
}

static void arrancar(nodo_t *x, uint8_t mac_last, const char *nombre)
{
    memset(x, 0, sizeof(*x));
    mp_reader_init(&x->rd);
    nucleo_io_t io = {io_write, io_now, io_rand, io_event, x};
    nucleo_init(&x->n, &io);
    nucleo_set_owner(&x->n, nombre, "");
    uint8_t priv[32];
    for (int i = 0; i < 32; i++)
        priv[i] = (uint8_t)io_rand(0);
    nucleo_set_private_key(&x->n, priv);
    nucleo_tick(&x->n);
    uint8_t info[12] = {MP_VERSION, MP_BOARD_HELTEC_V2_1, MP_CHIP_SX1276, 0x24, 0x0a, 0xc4, 0xaa, 0xbb, mac_last, 20, 1, 0};
    modem_dice(x, MP_INFO, info, sizeof(info));
    uint8_t ack[10] = {MP_OK, 20, 26, 0, 100, 0, 0, 0, 0, 0};
    mp_put32(ack + 6, 360000);
    modem_dice(x, MP_CONFIG_ACK, ack, sizeof(ack));
}

/* Saca lo que cada uno ha mandado al módem: los TX salen (TX_RESULT) y le llegan al otro (RX). */
static void aire(nodo_t *a, nodo_t *b, int entregar)
{
    for (int vuelta = 0; vuelta < 8; vuelta++) {
        int algo = 0;
        nodo_t *xs[2] = {a, b};
        for (int k = 0; k < 2; k++) {
            nodo_t *x = xs[k];
            int n = x->ntx;
            x->ntx = 0;
            for (int i = 0; i < n; i++) {
                if (x->tx[i].type != MP_TX)
                    continue;
                algo = 1;
                const uint8_t *pkt = x->tx[i].p + 6;
                size_t l = x->tx[i].len - 6;
                memcpy(x->ultimo_aire, pkt, l);
                x->ultimo_len = l;
                uint8_t res[5];
                memcpy(res, x->tx[i].p, 2);
                res[2] = MP_TX_SENT;
                mp_put16(res + 3, 500);
                modem_dice(x, MP_TX_RESULT, res, 5);
                if (entregar && x->otro) {
                    uint8_t rx[12 + MP_MAX_LORA];
                    memset(rx, 0, 12);
                    mp_put16(rx, (uint16_t)(int16_t)-80);
                    mp_put16(rx + 2, (uint16_t)(int16_t)(8 * 4));
                    memcpy(rx + 12, pkt, l);
                    modem_dice(x->otro, MP_RX, rx, 12 + l);
                }
            }
        }
        if (!algo)
            return;
    }
}

static const nucleo_event_t *buscar(nodo_t *x, nucleo_ev_type_t t)
{
    for (int i = x->nev - 1; i >= 0; i--)
        if (x->ev[i].type == t)
            return &x->ev[i];
    return 0;
}

int main(void)
{
    static nodo_t A, B;
    arrancar(&A, 0x01, "Nodo A");
    arrancar(&B, 0x02, "Nodo B");
    A.otro = &B;
    B.otro = &A;
    uint32_t na = A.n.my_num, nb = B.n.my_num;

    /* 0. Antes de conocerse: un directo no se puede mandar (Meshtastic rechaza los "legacy DM") */
    uint8_t err = 0;
    uint8_t data[32];
    size_t dl = 0;
    data[dl++] = 0x08; data[dl++] = 0x01; data[dl++] = 0x12; data[dl++] = 5;
    memcpy(data + dl, "hola!", 5); dl += 5;
    CHECK(nucleo_send_data(&A.n, nb, 0, data, dl, 0, 1, 0, &err) == 0 && err == NUCLEO_ERR_PKI_SEND_FAIL_PUBLIC_KEY);

    /* 1. NodeInfo de arranque con la clave pública: cada uno aprende la del otro */
    aire(&A, &B, 1);
    const nucleo_node_t *bn = nucleo_node(&A.n, nb), *an = nucleo_node(&B.n, na);
    CHECK(bn && bn->has_key && memcmp(bn->public_key, B.n.pub_key, 32) == 0);
    CHECK(an && an->has_key && memcmp(an->public_key, A.n.pub_key, 32) == 0);

    /* 2. Directo A -> B con want_ack: va con PKI (canal 0 en la cabecera, 12 bytes más) y B lo descifra */
    A.nev = B.nev = 0;
    uint32_t id = nucleo_send_text(&A.n, nb, 0, "pieza en el 4", 1);
    CHECK(id != 0);
    aire(&A, &B, 0);   /* sólo para ver lo que sale */
    CHECK(A.ultimo_aire[13] == 0);                          /* hash de canal 0 = PKI */
    CHECK(A.ultimo_len == 16 + 2 + 2 + 13 + 12);            /* cabecera + Data + 12 */
    CHECK(memmem(A.ultimo_aire, A.ultimo_len, "pieza", 5) == 0);   /* no va en claro */
    uint8_t rx[12 + MP_MAX_LORA];
    memset(rx, 0, 12);
    memcpy(rx + 12, A.ultimo_aire, A.ultimo_len);
    modem_dice(&B, MP_RX, rx, 12 + A.ultimo_len);
    CHECK(strcmp(B.texto, "pieza en el 4") == 0);
    const nucleo_event_t *pe = buscar(&B, NUCLEO_EV_PACKET);
    CHECK(pe && pe->pkt.pki == 1 && pe->pkt.from == na);

    /* 3. B confirma con un ACK que lleva la prueba de entrega; A da el envío por bueno */
    aire(&B, &A, 0);
    CHECK(B.ultimo_aire[13] == A.n.ch[0].hash);                 /* el ACK va por el canal, no con PKI */
    memcpy(rx + 12, B.ultimo_aire, B.ultimo_len);
    modem_dice(&A, MP_RX, rx, 12 + B.ultimo_len);
    const nucleo_event_t *ae = buscar(&A, NUCLEO_EV_ACK);
    CHECK(ae && ae->u.ack.request_id == id && ae->u.ack.error == 0 && ae->u.ack.from == nb && !ae->u.ack.local);
    /* el Routing del ACK: {0x18, 0x00, 0x22, 8, prueba} y la prueba es la del firmware */
    CHECK(A.routing_len == 12);
    if (A.routing_len == 12) {
        uint8_t sh[32], pr[8];
        CHECK(nucleo_pki_shared(A.n.priv_key, B.n.pub_key, sh));
        nucleo_ack_proof(sh, nb, na, id, A.routing, 2, pr);
        CHECK(A.routing[0] == 0x18 && A.routing[1] == 0 && A.routing[2] == 0x22 && A.routing[3] == 8 &&
              memcmp(A.routing + 4, pr, 8) == 0);
    }

    /* 4. Un tercero que no conocemos manda a B un PKI con want_ack: NAK PKI_UNKNOWN_PUBKEY */
    B.ntx = 0;
    uint8_t raro[12 + 16 + 20];
    memset(raro, 0, sizeof(raro));
    uint8_t *h = raro + 12;
    mp_put32(h, nb);
    mp_put32(h + 4, 0x0BADBEEF);
    mp_put32(h + 8, 0x777);
    h[12] = 3 | 0x08 | (3 << 5);
    h[13] = 0;   /* PKI */
    modem_dice(&B, MP_RX, raro, sizeof(raro));
    int nak = 0;
    for (int i = 0; i < B.ntx; i++)
        if (B.tx[i].type == MP_TX) {
            const uint8_t *k = B.tx[i].p + 6;
            if (mp_get32(k) == 0x0BADBEEF) {
                uint8_t d[64];
                size_t l = B.tx[i].len - 6 - 16;
                memcpy(d, k + 16, l);
                nucleo_channel_crypt(&B.n.ch[0], nb, mp_get32(k + 8), d, l);
                /* Data { portnum = 5, payload = { 0x18, 35 }, request_id = 0x777 } */
                nak = d[0] == 0x08 && d[1] == 0x05 && d[4] == 0x18 && d[5] == NUCLEO_ERR_PKI_UNKNOWN_PUBKEY;
            }
        }
    CHECK(nak);

    /* 5. A cambia de claves (reinstalado): su NodeInfo nueva se descarta en B y se avisa */
    B.nev = 0;
    uint8_t priv2[32];
    memset(priv2, 0x5A, 32);
    nucleo_set_private_key(&A.n, priv2);
    nucleo_send_nodeinfo(&A.n, NUCLEO_BROADCAST, 0);
    aire(&A, &B, 1);
    const nucleo_event_t *ne = buscar(&B, NUCLEO_EV_NODEINFO);
    CHECK(ne && ne->u.node.key_mismatch == 1);
    an = nucleo_node(&B.n, na);
    CHECK(an && memcmp(an->public_key, A.n.pub_key, 32) != 0);   /* se queda con la vieja */
    /* olvidándolo, la siguiente se acepta */
    CHECK(nucleo_forget_node(&B.n, na) == 0);
    nucleo_send_nodeinfo(&A.n, NUCLEO_BROADCAST, 0);
    aire(&A, &B, 1);
    an = nucleo_node(&B.n, na);
    CHECK(an && an->has_key && memcmp(an->public_key, A.n.pub_key, 32) == 0);

    /* 6. Difusión y posición siguen yendo por el canal (sin PKI) */
    nucleo_send_text(&A.n, NUCLEO_BROADCAST, 0, "a todos", 0);
    aire(&A, &B, 0);
    CHECK(A.ultimo_aire[13] == A.n.ch[0].hash);

    printf(fallos ? "MAL (%d fallos)\n" : "OK pki (%d fallos)\n", fallos);
    return fallos != 0;
}
