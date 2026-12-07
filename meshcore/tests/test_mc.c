/* Pruebas del núcleo MeshCore (mc.c) con varios nodos en el mismo proceso y un "aire" de juguete. GPL-3.0-or-later.
 * Cada nodo tiene su módem falso: contesta a HELLO/CONFIG y, al recibir un TX, entrega el paquete (pasado su tiempo
 * en el aire) a los nodos que lo oyen según la matriz alcance[][]. Reloj común que avanza de 10 en 10 ms. */
#include "mc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fallos;
#define CHECK(c) do { if (!(c)) { fallos++; printf("FALLO %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define NN 4
#define MAXQ 256
#define MAXEV 128

static uint32_t reloj = 5000;
static int alcance[NN][NN];
static int perder_hacia[NN];   /* el módem de este nodo no oye nada (para probar los fallos) */

typedef struct {
    mc_t mc;
    mp_reader_t rd;
    uint32_t rng;
    int id;
    struct { mc_ev_type_t type; char text[200]; int contact, channel; uint32_t ack_id; uint8_t error, implicit;
             uint16_t dtype; uint8_t dlen; uint8_t hops; } ev[MAXEV];
    int nev;
    int tx_count;
} nodo_t;
static nodo_t nodos[NN];
static int nnodos;

static struct { int used, dest; uint32_t at; uint8_t type; uint8_t p[MP_MAX_PAYLOAD]; size_t len; } cola[MAXQ];

static void encolar(int dest, uint32_t at, uint8_t type, const uint8_t *p, size_t len)
{
    for (int i = 0; i < MAXQ; i++)
        if (!cola[i].used) {
            cola[i].used = 1;
            cola[i].dest = dest;
            cola[i].at = at;
            cola[i].type = type;
            memcpy(cola[i].p, p, len);
            cola[i].len = len;
            return;
        }
    printf("cola del aire llena\n");
    fallos++;
}

static void entregar_rx(int dest, const uint8_t *pkt, size_t len, uint32_t at)
{
    uint8_t b[12 + MP_MAX_LORA];
    mp_put16(b, (uint16_t)-60);
    mp_put16(b + 2, (uint16_t)(int16_t)(8 * 4));
    mp_put32(b + 4, 0);
    mp_put32(b + 8, at);
    memcpy(b + 12, pkt, len);
    encolar(dest, at, MP_RX, b, 12 + len);
}

static void io_write(void *u, const uint8_t *buf, size_t len)
{
    nodo_t *nd = u;
    for (size_t i = 0; i < len; i++) {
        uint8_t type, seq;
        const uint8_t *p;
        size_t l;
        if (!mp_reader_push(&nd->rd, buf[i], &type, &seq, &p, &l))
            continue;
        uint8_t r[16 + MP_MAX_LORA];
        if (type == MP_HELLO) {
            memset(r, 0, 16);
            r[0] = MP_VERSION;
            r[1] = 1;
            r[2] = 1;
            for (int k = 0; k < 6; k++)
                r[3 + k] = (uint8_t)(0x10 * nd->id + k);
            r[9] = 20;
            encolar(nd->id, reloj + 5, MP_INFO, r, 12);
        } else if (type == MP_CONFIG) {
            memset(r, 0, 10);
            r[0] = MP_OK;
            r[1] = 14;
            mp_put16(r + 2, 17);
            encolar(nd->id, reloj + 5, MP_CONFIG_ACK, r, 10);
        } else if (type == MP_TX && l > 6) {
            const uint8_t *pkt = p + 6;
            size_t pl = l - 6;
            uint32_t toa = mc_time_on_air_ms(&nd->mc, pl);
            uint32_t fin = reloj + 20 + toa;
            nd->tx_count++;
            for (int k = 0; k < nnodos; k++)
                if (k != nd->id && alcance[nd->id][k] && !perder_hacia[k])
                    entregar_rx(k, pkt, pl, fin);
            memcpy(r, p, 2);
            r[2] = MP_TX_SENT;
            mp_put16(r + 3, (uint16_t)toa);
            encolar(nd->id, fin, MP_TX_RESULT, r, 5);
        }
    }
}

static int getenv_log(void) { return getenv("MC_LOG") != 0; }

static uint32_t io_now(void *u) { (void)u; return reloj; }
static uint32_t io_unix(void *u) { (void)u; return 1765000000u + reloj / 1000; }
static uint32_t io_rand(void *u)
{
    nodo_t *nd = u;
    nd->rng = nd->rng * 1103515245u + 12345u;
    return nd->rng >> 1;
}
static void io_event(void *u, const mc_event_t *ev)
{
    nodo_t *nd = u;
    if (ev->type == MC_EV_PACKET || ev->type == MC_EV_STATUS || ev->type == MC_EV_TX_RESULT)
        return;
    if (ev->type == MC_EV_LOG && getenv_log())
        printf("  [%c] %s\n", 'A' + nd->id, ev->u.text);
    if (nd->nev >= MAXEV)
        return;
    __typeof__(nd->ev[0]) *e = &nd->ev[nd->nev++];
    memset(e, 0, sizeof(*e));
    e->type = ev->type;
    e->contact = ev->pkt.contact;
    e->channel = ev->pkt.channel;
    e->hops = ev->pkt.hops;
    if (ev->type == MC_EV_TEXT || ev->type == MC_EV_LOG)
        snprintf(e->text, sizeof(e->text), "%s", ev->u.text);
    if (ev->type == MC_EV_ADVERT) {
        snprintf(e->text, sizeof(e->text), "%s", ev->u.advert.c->name);
        e->contact = ev->u.advert.contact;
    }
    if (ev->type == MC_EV_DATA) {
        e->dtype = ev->u.data.type;
        e->dlen = ev->u.data.len;
        memcpy(e->text, ev->u.data.data, ev->u.data.len < sizeof(e->text) ? ev->u.data.len : sizeof(e->text));
    }
    if (ev->type == MC_EV_PATH)
        e->contact = ev->u.path.contact;
    if (ev->type == MC_EV_ACK) {
        e->ack_id = ev->u.ack.id;
        e->error = ev->u.ack.error;
        e->implicit = ev->u.ack.implicit;
        e->contact = ev->u.ack.contact;
    }
}

/* ------------------------------------------------------------------ montaje */
static void semilla(int k, uint8_t seed[32])
{
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(k * 37 + i * 11 + 1);
}

static void crear(int n, const mc_role_t *roles)
{
    memset(nodos, 0, sizeof(nodos));
    memset(cola, 0, sizeof(cola));
    memset(perder_hacia, 0, sizeof(perder_hacia));
    nnodos = n;
    for (int k = 0; k < n; k++) {
        nodo_t *nd = &nodos[k];
        nd->id = k;
        nd->rng = 1234u + 977u * (uint32_t)k;
        mp_reader_init(&nd->rd);
        mc_io_t io = {io_write, io_now, io_unix, io_rand, io_event, nd};
        mc_init(&nd->mc, &io);
        uint8_t seed[32], prv[64], pub[32];
        semilla(k, seed);
        mc_ed25519_keypair(seed, prv, pub);
        mc_set_identity(&nd->mc, prv);
        char name[8] = {(char)('A' + k), 0};
        mc_set_name(&nd->mc, name);
        mc_set_role(&nd->mc, roles ? roles[k] : MC_ROLE_CLIENT);
    }
}

static void correr(uint32_t ms)
{
    uint32_t fin = reloj + ms;
    while ((int32_t)(reloj - fin) < 0) {
        for (int i = 0; i < MAXQ; i++)
            if (cola[i].used && (int32_t)(reloj - cola[i].at) >= 0) {
                cola[i].used = 0;
                uint8_t wire[MP_MAX_WIRE];
                size_t w = mp_frame_build(cola[i].type, 1, cola[i].p, cola[i].len, wire);
                mc_feed(&nodos[cola[i].dest].mc, wire, w);
            }
        for (int k = 0; k < nnodos; k++)
            mc_tick(&nodos[k].mc);
        reloj += 10;
    }
}

static void limpiar_eventos(void)
{
    for (int k = 0; k < nnodos; k++)
        nodos[k].nev = 0;
}

static int cuenta(int k, mc_ev_type_t t)
{
    int c = 0;
    for (int i = 0; i < nodos[k].nev; i++)
        c += nodos[k].ev[i].type == t;
    return c;
}

static const __typeof__(nodos[0].ev[0]) *busca(int k, mc_ev_type_t t)
{
    for (int i = 0; i < nodos[k].nev; i++)
        if (nodos[k].ev[i].type == t)
            return &nodos[k].ev[i];
    return 0;
}

static int contacto(int k, int de)
{
    return mc_contact_by_pub(&nodos[k].mc, nodos[de].mc.pub, MC_PUB_KEY);
}

static void todos_con_todos(int n)
{
    memset(alcance, 0, sizeof(alcance));
    for (int a = 0; a < n; a++)
        for (int b = 0; b < n; b++)
            alcance[a][b] = a != b;
}

static void en_linea(int n)   /* 0 - 1 - 2 - ... */
{
    memset(alcance, 0, sizeof(alcance));
    for (int a = 0; a + 1 < n; a++)
        alcance[a][a + 1] = alcance[a + 1][a] = 1;
}

/* ------------------------------------------------------------------ pruebas */
static void dos_nodos(void)
{
    printf("dos nodos: anuncios, canal Public, directos\n");
    todos_con_todos(2);
    crear(2, 0);
    correr(20000);
    CHECK(nodos[0].mc.configured && nodos[1].mc.configured);
    int ab = contacto(0, 1), ba = contacto(1, 0);
    CHECK(ab >= 0 && ba >= 0);
    if (ab < 0 || ba < 0)
        return;
    CHECK(strcmp(mc_contact(&nodos[0].mc, ab)->name, "B") == 0);
    CHECK(mc_contact(&nodos[0].mc, ab)->type == MC_ADV_CHAT);
    CHECK(mc_contact(&nodos[0].mc, ab)->out_path_len == MC_PATH_UNKNOWN);

    /* canal Public */
    limpiar_eventos();
    uint8_t err = 0;
    uint32_t id = mc_send_channel_text(&nodos[0].mc, 0, "hola a todos", 0, &err);
    CHECK(id != 0);
    correr(3000);
    const __typeof__(nodos[0].ev[0]) *e = busca(1, MC_EV_TEXT);
    CHECK(e && strcmp(e->text, "A: hola a todos") == 0 && e->channel == 0 && e->contact == -1);
    CHECK(cuenta(1, MC_EV_TEXT) == 1);

    /* canal "#caza" sólo en B: A no lo tiene, así que B no recibe nada en él; luego los dos */
    CHECK(mc_set_hashtag_channel(&nodos[1].mc, 1, "#caza") == 0);
    CHECK(mc_send_channel_text(&nodos[0].mc, 1, "x", 0, &err) == 0 && err == MC_ERR_NO_CHANNEL);
    CHECK(mc_set_hashtag_channel(&nodos[0].mc, 3, "#caza") == 0);   /* índice distinto: da igual */
    limpiar_eventos();
    uint8_t toque[3] = {1, 2, 3};
    CHECK(mc_send_channel_data(&nodos[0].mc, 3, 0xFF00, toque, 3, 0, &err) != 0);
    correr(3000);
    e = busca(1, MC_EV_DATA);
    CHECK(e && e->channel == 1 && e->dtype == 0xFF00 && e->dlen == 3 && memcmp(e->text, toque, 3) == 0);

    /* directo: el primero va por inundación y vuelve el camino con el ACK */
    limpiar_eventos();
    id = mc_send_text(&nodos[0].mc, ab, "hola B", &err);
    CHECK(id != 0);
    correr(5000);
    e = busca(1, MC_EV_TEXT);
    CHECK(e && strcmp(e->text, "hola B") == 0 && e->contact == ba && e->channel == -1);
    e = busca(0, MC_EV_ACK);
    CHECK(e && e->ack_id == id && e->error == MC_ACK_OK && !e->implicit);
    CHECK(mc_contact(&nodos[0].mc, ab)->out_path_len == 0);   /* directo, sin saltos */
    CHECK(mc_contact(&nodos[1].mc, ba)->out_path_len == 0);   /* camino recíproco */
    CHECK(cuenta(0, MC_EV_PATH) == 1);

    /* el segundo ya va en directo */
    limpiar_eventos();
    id = mc_send_text(&nodos[1].mc, ba, "hola A", &err);
    correr(3000);
    e = busca(0, MC_EV_TEXT);
    CHECK(e && strcmp(e->text, "hola A") == 0);
    e = busca(1, MC_EV_ACK);
    CHECK(e && e->ack_id == id && e->error == MC_ACK_OK);
    CHECK(cuenta(1, MC_EV_PATH) == 0);

    /* errores */
    CHECK(mc_send_text(&nodos[0].mc, 99, "x", &err) == 0 && err == MC_ERR_UNKNOWN_CONTACT);
    char largo[200];
    memset(largo, 'x', sizeof(largo) - 1);
    largo[sizeof(largo) - 1] = 0;
    CHECK(mc_send_text(&nodos[0].mc, ab, largo, &err) == 0 && err == MC_ERR_TOO_LARGE);
}

static void tres_en_linea(void)
{
    printf("A - R - C con R repetidor: inundación, camino aprendido, directo por R, ACK implícito de canal\n");
    mc_role_t roles[3] = {MC_ROLE_CLIENT, MC_ROLE_REPEATER, MC_ROLE_CLIENT};
    en_linea(3);
    crear(3, roles);
    correr(25000);
    int ac = contacto(0, 2), ca = contacto(2, 0), ar = contacto(0, 1);
    CHECK(ac >= 0 && ca >= 0 && ar >= 0);
    if (ac < 0 || ca < 0 || ar < 0)
        return;
    CHECK(mc_contact(&nodos[0].mc, ar)->type == MC_ADV_REPEATER);
    CHECK(mc_contact(&nodos[0].mc, ac)->hops == 1);

    limpiar_eventos();
    uint8_t err;
    uint32_t id = mc_send_text(&nodos[0].mc, ac, "por el repetidor", &err);
    correr(8000);
    const __typeof__(nodos[0].ev[0]) *e = busca(2, MC_EV_TEXT);
    CHECK(e && strcmp(e->text, "por el repetidor") == 0 && e->hops == 1);
    e = busca(0, MC_EV_ACK);
    CHECK(e && e->ack_id == id && e->error == MC_ACK_OK);
    const mc_contact_t *c = mc_contact(&nodos[0].mc, ac);
    CHECK(c->out_path_len == 1 && c->out_path[0] == nodos[1].mc.pub[0]);
    c = mc_contact(&nodos[2].mc, ca);
    CHECK(c->out_path_len == 1 && c->out_path[0] == nodos[1].mc.pub[0]);

    /* ahora en directo por R */
    limpiar_eventos();
    int tx_r = nodos[1].tx_count;
    id = mc_send_text(&nodos[2].mc, ca, "vuelta en directo", &err);
    correr(5000);
    e = busca(0, MC_EV_TEXT);
    CHECK(e && strcmp(e->text, "vuelta en directo") == 0 && e->hops == 0xFF);
    e = busca(2, MC_EV_ACK);
    CHECK(e && e->ack_id == id && e->error == MC_ACK_OK);
    CHECK(nodos[1].tx_count - tx_r == 2);   /* el mensaje y su ACK, nada más */

    /* canal con ACK implícito: A oye a R reenviar su mensaje */
    limpiar_eventos();
    id = mc_send_channel_text(&nodos[0].mc, 0, "eco", 1, &err);
    correr(4000);
    e = busca(0, MC_EV_ACK);
    CHECK(e && e->ack_id == id && e->error == MC_ACK_OK && e->implicit);
    e = busca(2, MC_EV_TEXT);
    CHECK(e && strcmp(e->text, "A: eco") == 0 && e->hops == 1);
    CHECK(cuenta(2, MC_EV_TEXT) == 1);

    /* un cliente no repite: C no reenvía nada a B (B no existe), y A no oye a C */
    CHECK(alcance[0][2] == 0);
}

static void fallos_de_entrega(void)
{
    printf("contacto que ya no está: reintentos, vuelta a inundar y fallo\n");
    mc_role_t roles[3] = {MC_ROLE_CLIENT, MC_ROLE_REPEATER, MC_ROLE_CLIENT};
    en_linea(3);
    crear(3, roles);
    correr(25000);
    int ac = contacto(0, 2);
    CHECK(ac >= 0);
    if (ac < 0)
        return;
    uint8_t err;
    mc_send_text(&nodos[0].mc, ac, "primero", &err);
    correr(8000);
    CHECK(mc_contact(&nodos[0].mc, ac)->out_path_len == 1);
    perder_hacia[2] = 1;   /* C se apaga */
    limpiar_eventos();
    uint32_t id = mc_send_text(&nodos[0].mc, ac, "¿sigues ahí?", &err);
    correr(60000);
    const __typeof__(nodos[0].ev[0]) *e = busca(0, MC_EV_ACK);
    CHECK(e && e->ack_id == id && e->error == MC_ERR_MAX_RETRANSMIT);
    CHECK(cuenta(0, MC_EV_ACK) == 1);
    CHECK(mc_contact(&nodos[0].mc, ac)->out_path_len == MC_PATH_UNKNOWN);   /* el último intento, por inundación */
    perder_hacia[2] = 0;
}

static void anuncios_malos(void)
{
    printf("anuncios: firma falsa, repetidos, propios\n");
    todos_con_todos(2);
    crear(2, 0);
    correr(20000);
    /* construir a mano un anuncio de un tercero */
    uint8_t seed[32], prv[64], pub[32];
    semilla(9, seed);
    mc_ed25519_keypair(seed, prv, pub);
    uint8_t pkt[200], msg[80];
    size_t k = 0;
    pkt[k++] = (uint8_t)(MC_PT_ADVERT << 2) | MC_RT_FLOOD;
    pkt[k++] = 0;
    memcpy(pkt + k, pub, 32);
    uint32_t ts = 1765000100;
    memcpy(pkt + k + 32, &ts, 4);
    uint8_t ad[] = {0x81, 'Z', 'o', 'e'};
    memcpy(msg, pub, 32);
    memcpy(msg + 32, &ts, 4);
    memcpy(msg + 36, ad, sizeof(ad));
    mc_ed25519_sign(pkt + k + 36, msg, 36 + sizeof(ad), pub, prv);
    memcpy(pkt + k + 100, ad, sizeof(ad));
    size_t len = k + 100 + sizeof(ad);

    limpiar_eventos();
    pkt[k + 40] ^= 1;   /* firma estropeada */
    entregar_rx(0, pkt, len, reloj);
    correr(100);
    CHECK(cuenta(0, MC_EV_ADVERT) == 0);
    CHECK(mc_contact_by_pub(&nodos[0].mc, pub, 32) == -1);
    pkt[k + 40] ^= 1;
    entregar_rx(0, pkt, len, reloj);
    correr(100);
    CHECK(cuenta(0, MC_EV_ADVERT) == 1);
    int z = mc_contact_by_pub(&nodos[0].mc, pub, 32);
    CHECK(z >= 0 && strcmp(mc_contact(&nodos[0].mc, z)->name, "Zoe") == 0);
    /* el mismo otra vez (como si llegase por otro camino): duplicado */
    pkt[1] = 1;
    pkt[2] = 0x77;
    memmove(pkt + 3, pkt + 2, len - 2);
    pkt[2] = 0x77;
    entregar_rx(0, pkt, len + 1, reloj);
    correr(100);
    CHECK(cuenta(0, MC_EV_ADVERT) == 1);
    /* prefijo de clave */
    CHECK(mc_contact_by_pub(&nodos[0].mc, pub, 4) == z);
    CHECK(mc_short_id(pub) == ((uint32_t)pub[0] << 24 | (uint32_t)pub[1] << 16 | (uint32_t)pub[2] << 8 | pub[3]));
}

static void paquetes_raros(void)
{
    printf("paquetes cortos o mal formados\n");
    todos_con_todos(2);
    crear(2, 0);
    correr(20000);
    uint8_t basura[][8] = {{0}, {0x15}, {0x15, 0xFF}, {0x15, 0xC1, 1, 2, 3, 4}, {0x40 | 0x15, 0}, {0x14, 0, 1}};
    size_t lens[] = {1, 1, 2, 6, 2, 3};
    for (unsigned i = 0; i < sizeof(lens) / sizeof(lens[0]); i++)
        entregar_rx(0, basura[i], lens[i], reloj);
    uint8_t largo[255];
    memset(largo, 0x41, sizeof(largo));
    largo[0] = 0x15;
    largo[1] = 0x3F;   /* 63 saltos de 1 byte: 63 + 2 + 190 de carga, demasiado */
    entregar_rx(0, largo, 255, reloj);
    correr(200);
    CHECK(cuenta(0, MC_EV_TEXT) == 0);
}

static void quien_repite(void)
{
    printf("los clientes no repiten; lo que es para uno no se repite\n");
    en_linea(3);   /* A - B - C, B cliente: A y C no llegan a conocerse */
    crear(3, 0);
    correr(25000);
    CHECK(contacto(0, 2) == -1 && contacto(2, 0) == -1);
    CHECK(contacto(0, 1) >= 0 && contacto(2, 1) >= 0);

    mc_role_t roles[3] = {MC_ROLE_CLIENT, MC_ROLE_REPEATER, MC_ROLE_CLIENT};
    crear(3, roles);
    correr(25000);
    int ar = contacto(0, 1);
    CHECK(ar >= 0);
    if (ar < 0)
        return;
    uint8_t err;
    int antes = nodos[1].tx_count;
    limpiar_eventos();
    mc_send_text(&nodos[0].mc, ar, "para el repetidor", &err);
    correr(6000);
    CHECK(cuenta(1, MC_EV_TEXT) == 1);
    CHECK(nodos[1].tx_count - antes == 1);   /* sólo el camino de vuelta con el ACK, no el mensaje */
}

static void paquetes_de_fuera(void)
{
    /* Armados en Python (PyNaCl + cryptography) siguiendo MeshCore, sin usar este código: un anuncio firmado de
     * "Pyth" (semilla 1..32) y un texto en Public. */
    printf("paquetes armados fuera (Python): anuncio y texto en Public\n");
    static const char *advert =
        "110079b5562e8fe654f94078b112e8a98ba7901f853ae695bed7e0e3910bad04966440c3336905e771dc5d92c9facd67"
        "a12d43a291ce41176de816f0385928243a6fe6af6582890a8868bc8d07af68e89da8465462bb47ded3b1ee94d87c3539"
        "cacff6f8d60d8150797468";
    static const char *grp =
        "1500110425f853423c5f16d3a056707de46ae88fd6f1cb6969c0f7d9c0130c8f24d189fbf3";
    todos_con_todos(2);
    crear(2, 0);
    correr(20000);
    limpiar_eventos();
    uint8_t b[255];
    size_t n = 0;
    for (const char *h = advert; h[0] && h[1]; h += 2) { unsigned v; sscanf(h, "%2x", &v); b[n++] = (uint8_t)v; }
    entregar_rx(0, b, n, reloj);
    n = 0;
    for (const char *h = grp; h[0] && h[1]; h += 2) { unsigned v; sscanf(h, "%2x", &v); b[n++] = (uint8_t)v; }
    entregar_rx(0, b, n, reloj + 500);
    correr(1000);
    const __typeof__(nodos[0].ev[0]) *e = busca(0, MC_EV_ADVERT);
    CHECK(e && strcmp(e->text, "Pyth") == 0 && e->contact >= 0);
    e = busca(0, MC_EV_TEXT);
    CHECK(e && strcmp(e->text, "Pyth: hola desde Python") == 0 && e->channel == 0);
}

int main(void)
{
    dos_nodos();
    tres_en_linea();
    fallos_de_entrega();
    anuncios_malos();
    paquetes_raros();
    quien_repite();
    paquetes_de_fuera();
    if (fallos) {
        printf("test_mc: %d fallos\n", fallos);
        return 1;
    }
    printf("test_mc: todo bien\n");
    return 0;
}
