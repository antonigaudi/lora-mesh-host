/* NÚCLEO compatible con MeshCore sobre nuestro módem. Ver mc.h. GPL-3.0-or-later.
 * Referencia: MeshCore v1.19.0 (src/Mesh.cpp, src/Dispatcher.cpp, src/Packet.cpp, src/helpers/BaseChatMesh.cpp,
 * examples/companion_radio/MyMesh.cpp, examples/simple_repeater/MyMesh.cpp). */
#include "mc.h"
#include "nucleo_cripto.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define SYNC_WORD 0x12             /* RADIOLIB_SX126X_SYNC_WORD_PRIVATE (también en el SX1276) */
#define HELLO_RETRY_MS 2000
#define STATUS_EVERY_MS 30000
#define MODEM_SILENT_MS 65000
#define MODEM_TX_GIVEUP_MS 60000   /* sin TX_RESULT: se da el paquete por perdido */
#define TXT_ACK_DELAY 200
#define PATH_RECIPROCAL_DELAY 500
#define SEND_TIMEOUT_BASE 500
#define FLOOD_TIMEOUT_FACTOR 16
#define DIRECT_PERHOP_FACTOR 6
#define DIRECT_PERHOP_EXTRA 250
#define TX_DELAY_FACTOR_X10 5      /* tx_delay_factor 0,5 (inundación) */
#define DIRECT_DELAY_FACTOR_X10 3  /* direct_tx_delay_factor 0,3 (repetidor) */
#define ATTEMPTS 3                 /* intentos de un directo (el tercero, por inundación) */
#define ADVERT_FLOOD_MAX 8
#define TXT_TYPE_PLAIN 0
#define TXT_TYPE_SIGNED 2
#define REL_DIRECT 1
#define REL_CHANNEL 2

static const uint8_t PUBLIC_PSK[16] = {0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a,
                                       0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72};

/* ------------------------------------------------------------------ paquete (Packet.cpp) */
typedef struct {
    uint8_t header;
    uint8_t tc[4];             /* códigos de transporte, tal cual */
    uint8_t path_len;
    uint8_t path[MC_MAX_PATH];
    uint8_t payload[MC_MAX_PAYLOAD + 16];
    uint8_t payload_len;
    uint8_t no_retransmit;     /* markDoNotRetransmit */
} pkt_t;

static uint8_t route(const pkt_t *p) { return p->header & 3; }
static uint8_t ptype(const pkt_t *p) { return (p->header >> 2) & 15; }
static int has_tc(const pkt_t *p) { return route(p) == MC_RT_TRANSPORT_FLOOD || route(p) == MC_RT_TRANSPORT_DIRECT; }
static int is_flood(const pkt_t *p) { return route(p) == MC_RT_FLOOD || route(p) == MC_RT_TRANSPORT_FLOOD; }
static uint8_t hash_size(uint8_t pl) { return (uint8_t)((pl >> 6) + 1); }
static uint8_t hash_count(uint8_t pl) { return pl & 63; }
static unsigned path_bytes(uint8_t pl) { return (unsigned)hash_size(pl) * hash_count(pl); }
static int path_len_ok(uint8_t pl) { return hash_size(pl) != 4 && path_bytes(pl) <= MC_MAX_PATH; }

static int pkt_parse(pkt_t *p, const uint8_t *raw, size_t len)
{
    size_t i = 0;
    memset(p, 0, sizeof(*p));
    if (len < 2)
        return -1;
    p->header = raw[i++];
    if ((p->header >> 6) != 0)   /* sólo carga versión 1 */
        return -1;
    if (has_tc(p)) {
        if (len < 6)
            return -1;
        memcpy(p->tc, raw + i, 4);
        i += 4;
    }
    if (i >= len)
        return -1;
    p->path_len = raw[i++];
    if (!path_len_ok(p->path_len) || i + path_bytes(p->path_len) > len)
        return -1;
    memcpy(p->path, raw + i, path_bytes(p->path_len));
    i += path_bytes(p->path_len);
    if (len - i > MC_MAX_PAYLOAD)
        return -1;
    p->payload_len = (uint8_t)(len - i);
    memcpy(p->payload, raw + i, p->payload_len);
    return 0;
}

static size_t pkt_build(const pkt_t *p, uint8_t *out)
{
    size_t i = 0;
    out[i++] = p->header;
    if (has_tc(p)) {
        memcpy(out + i, p->tc, 4);
        i += 4;
    }
    out[i++] = p->path_len;
    memcpy(out + i, p->path, path_bytes(p->path_len));
    i += path_bytes(p->path_len);
    memcpy(out + i, p->payload, p->payload_len);
    return i + p->payload_len;
}

/* calculatePacketHash: SHA-256(tipo | [path_len u16 LE si TRACE] | carga)[0..8) */
static void pkt_hash(const pkt_t *p, uint8_t out[8])
{
    nc_sha256_t s;
    uint8_t t = ptype(p), h[32], pl[2] = {p->path_len, 0};
    nc_sha256_init(&s);
    nc_sha256_update(&s, &t, 1);
    if (t == MC_PT_TRACE)
        nc_sha256_update(&s, pl, 2);
    nc_sha256_update(&s, p->payload, p->payload_len);
    nc_sha256_final(&s, h);
    memcpy(out, h, 8);
}

/* ------------------------------------------------------------------ utilidades */
static void emit(mc_t *n, mc_event_t *ev)
{
    if (n->io.event)
        n->io.event(n->io.user, ev);
}

static void logf_(mc_t *n, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
static void logf_(mc_t *n, const char *fmt, ...)
{
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = MC_EV_LOG;
    ev.u.text = b;
    emit(n, &ev);
}

static uint32_t now(mc_t *n) { return n->io.now_ms(n->io.user); }
static uint32_t rnd(mc_t *n) { return n->io.random32(n->io.user); }
static uint32_t rnd_range(mc_t *n, uint32_t lo, uint32_t hi) { return hi > lo ? lo + rnd(n) % (hi - lo) : lo; }

/* RTCClock::getCurrentTimeUnique. Sin hora del host, la del último anuncio oído + 1 (bootstrapRTCfromContacts). */
static uint32_t unix_now(mc_t *n)
{
    uint32_t t = n->io.unix_time ? n->io.unix_time(n->io.user) : 0;
    if (!t)
        for (int i = 0; i < MC_MAX_CONTACTS; i++)
            if (n->contacts[i].used && n->contacts[i].last_advert >= t)
                t = n->contacts[i].last_advert + 1;
    return t;
}
static uint32_t unix_unique(mc_t *n)
{
    uint32_t t = unix_now(n);
    if (t <= n->last_unique)
        t = ++n->last_unique;
    else
        n->last_unique = t;
    return t;
}

static void send_modem(mc_t *n, uint8_t type, const uint8_t *p, size_t len)
{
    uint8_t wire[MP_MAX_WIRE];
    size_t w = mp_frame_build(type, ++n->seq ? n->seq : ++n->seq, p, len, wire);
    if (w)
        n->io.write(n->io.user, wire, w);
}

uint32_t mc_short_id(const uint8_t pub[MC_PUB_KEY])
{
    return ((uint32_t)pub[0] << 24) | ((uint32_t)pub[1] << 16) | ((uint32_t)pub[2] << 8) | pub[3];
}

/* Tiempo en el aire (fórmula de Semtech, cabecera explícita y CRC), en ms. */
static uint32_t toa_ms(uint8_t sf, uint32_t bw_hz, uint8_t cr, uint16_t preamble, size_t len)
{
    if (!bw_hz || !sf)
        return 0;
    double tsym = (double)(1UL << sf) * 1000.0 / bw_hz;
    int de = tsym > 16.0;
    double num = 8.0 * len - 4.0 * sf + 28 + 16;
    double den = 4.0 * (sf - 2 * de);
    long blocks = (long)((num + den - 1) / den);
    if (num <= 0)
        blocks = 0;
    double nsym = 8 + blocks * (cr);
    return (uint32_t)((preamble + 4.25) * tsym + nsym * tsym + 0.5);
}
uint32_t mc_time_on_air_ms(const mc_t *n, size_t len) { return toa_ms(n->sf, n->bw_hz, n->cr, n->preamble, len); }

/* ------------------------------------------------------------------ duplicados (SimpleMeshTables) */
static int was_seen(const mc_t *n, const uint8_t h[8])
{
    for (int i = 0; i < MC_SEEN; i++)
        if (memcmp(n->seen[i], h, 8) == 0)
            return 1;
    return 0;
}
static void mark_seen(mc_t *n, const uint8_t h[8])
{
    memcpy(n->seen[n->seen_pos], h, 8);
    n->seen_pos = (uint16_t)((n->seen_pos + 1) % MC_SEEN);
}

/* ------------------------------------------------------------------ cola de salida (Dispatcher) */
static void txq_dispatch(mc_t *n)
{
    if (!n->configured)
        return;
    uint32_t t = now(n);
    int best = -1;
    for (int i = 0; i < MC_TXQ; i++) {
        if (!n->txq[i].used)
            continue;
        if (n->txq[i].in_modem)
            return;   /* de uno en uno: así manda la prioridad, no la cola del módem */
        if ((int32_t)(t - n->txq[i].due_ms) < 0)
            continue;
        if (best < 0 || n->txq[i].pri < n->txq[best].pri ||
            (n->txq[i].pri == n->txq[best].pri && (int32_t)(n->txq[i].due_ms - n->txq[best].due_ms) < 0))
            best = i;
    }
    if (best < 0)
        return;
    uint8_t b[6 + MP_MAX_LORA];
    uint16_t txid = ++n->next_txid ? n->next_txid : ++n->next_txid;
    mp_put16(b, txid);
    mp_put16(b + 2, 0);   /* el retardo aleatorio ya lo ha puesto el núcleo; el módem sólo hace CAD */
    mp_put16(b + 4, 0);
    memcpy(b + 6, n->txq[best].pkt, n->txq[best].len);
    send_modem(n, MP_TX, b, 6u + n->txq[best].len);
    n->txq[best].txid = txid;
    n->txq[best].in_modem = 1;
    n->txq[best].due_ms = t;   /* desde aquí, cuándo se entregó al módem */
}

static int txq_add(mc_t *n, const pkt_t *p, uint8_t pri, uint32_t delay_ms, uint32_t own_id)
{
    for (int i = 0; i < MC_TXQ; i++)
        if (!n->txq[i].used) {
            n->txq[i].len = (uint8_t)pkt_build(p, n->txq[i].pkt);
            n->txq[i].used = 1;
            n->txq[i].in_modem = 0;
            n->txq[i].pri = pri;
            n->txq[i].due_ms = now(n) + delay_ms;
            n->txq[i].own_id = own_id;
            txq_dispatch(n);
            return 0;
        }
    logf_(n, "cola de salida llena: se descarta un paquete");
    return -1;
}

int mc_tx_free(const mc_t *n)
{
    int f = 0;
    for (int i = 0; i < MC_RELIABLE; i++)
        f += !n->rel[i].used;
    return f;
}

/* Mesh::sendFlood / sendDirect / sendZeroHop: marcan el paquete como visto para no repetir el eco */
static int send_flood(mc_t *n, pkt_t *p, uint32_t delay, uint32_t own_id)
{
    uint8_t h[8], pri = ptype(p) == MC_PT_PATH ? 2 : ptype(p) == MC_PT_ADVERT ? 3 : 1;
    p->header = (uint8_t)((p->header & ~3) | MC_RT_FLOOD);
    p->path_len = 0;
    pkt_hash(p, h);
    mark_seen(n, h);
    return txq_add(n, p, pri, delay, own_id);
}

static int send_direct(mc_t *n, pkt_t *p, const uint8_t *path, uint8_t path_len, uint32_t delay, uint32_t own_id)
{
    uint8_t h[8];
    p->header = (uint8_t)((p->header & ~3) | MC_RT_DIRECT);
    p->path_len = path_len;
    memcpy(p->path, path, path_bytes(path_len));
    pkt_hash(p, h);
    mark_seen(n, h);
    return txq_add(n, p, ptype(p) == MC_PT_PATH ? 1 : 0, delay, own_id);
}

static int send_zero_hop(mc_t *n, pkt_t *p, uint32_t delay)
{
    return send_direct(n, p, 0, 0, delay, 0);
}

/* ------------------------------------------------------------------ contactos */
const mc_contact_t *mc_contact(const mc_t *n, int idx)
{
    return idx >= 0 && idx < MC_MAX_CONTACTS && n->contacts[idx].used ? &n->contacts[idx] : 0;
}

int mc_contact_by_pub(const mc_t *n, const uint8_t *prefix, size_t len)
{
    int found = -1;
    for (int i = 0; i < MC_MAX_CONTACTS; i++)
        if (n->contacts[i].used && memcmp(n->contacts[i].pub, prefix, len) == 0) {
            if (found >= 0)
                return -2;
            found = i;
        }
    return found;
}

static int contact_alloc(mc_t *n)
{
    int oldest = -1;
    for (int i = 0; i < MC_MAX_CONTACTS; i++) {
        if (!n->contacts[i].used)
            return i;
        if (!(n->contacts[i].flags & 1) && (oldest < 0 || n->contacts[i].lastmod < n->contacts[oldest].lastmod))
            oldest = i;
    }
    return oldest;   /* shouldOverwriteWhenFull: el más antiguo que no sea favorito */
}

int mc_contact_add(mc_t *n, const uint8_t pub[MC_PUB_KEY], const char *name, uint8_t type, uint32_t last_advert,
                   int32_t lat, int32_t lon, uint8_t out_path_len, const uint8_t *out_path)
{
    int i = mc_contact_by_pub(n, pub, MC_PUB_KEY);
    if (i < 0)
        i = contact_alloc(n);
    if (i < 0)
        return -1;
    mc_contact_t *c = &n->contacts[i];
    memset(c, 0, sizeof(*c));
    memcpy(c->pub, pub, MC_PUB_KEY);
    snprintf(c->name, sizeof(c->name), "%s", name ? name : "");
    c->type = type;
    c->last_advert = last_advert;
    c->lat = lat;
    c->lon = lon;
    c->lastmod = last_advert;
    c->hops = 0xFF;
    c->out_path_len = MC_PATH_UNKNOWN;
    if (out_path_len != MC_PATH_UNKNOWN && out_path && path_len_ok(out_path_len)) {
        c->out_path_len = out_path_len;
        memcpy(c->out_path, out_path, path_bytes(out_path_len));
    }
    c->used = 1;
    return i;
}

int mc_contact_forget(mc_t *n, int idx)
{
    if (!mc_contact(n, idx))
        return -1;
    memset(&n->contacts[idx], 0, sizeof(n->contacts[idx]));
    return 0;
}

int mc_contact_reset_path(mc_t *n, int idx)
{
    if (!mc_contact(n, idx))
        return -1;
    n->contacts[idx].out_path_len = MC_PATH_UNKNOWN;
    return 0;
}

static const uint8_t *contact_secret(mc_t *n, mc_contact_t *c)
{
    if (!c->has_shared) {
        if (!n->has_keys || !mc_shared_secret(c->shared, c->pub, n->prv))
            return 0;
        c->has_shared = 1;
    }
    return c->shared;
}

/* ------------------------------------------------------------------ armar cargas (Mesh::create*) */
/* hash destino | hash origen | MAC + cifrado */
static int make_datagram(mc_t *n, pkt_t *p, uint8_t type, mc_contact_t *dest, const uint8_t *secret,
                         const uint8_t *data, size_t len)
{
    if (len + MC_MAC + MC_BLOCK - 1 > MC_MAX_PAYLOAD - 2)
        return -1;
    memset(p, 0, sizeof(*p));
    p->header = (uint8_t)(type << 2);
    p->payload[0] = dest->pub[0];
    p->payload[1] = n->pub[0];
    p->payload_len = (uint8_t)(2 + mc_encrypt_then_mac(secret, p->payload + 2, data, len));
    return 0;
}

/* createPathReturn: el camino por el que nos ha llegado (para que el otro lo use al contestar) + extra */
static int make_path_return(mc_t *n, pkt_t *p, uint8_t dest_hash, const uint8_t *secret, const uint8_t *path,
                            uint8_t path_len, uint8_t extra_type, const uint8_t *extra, size_t extra_len)
{
    uint8_t d[MC_MAX_PAYLOAD];
    size_t k = 0, pb = path_bytes(path_len);
    if (pb + extra_len + 5 > MC_MAX_PAYLOAD - 2 - MC_BLOCK)
        return -1;
    d[k++] = path_len;
    memcpy(d + k, path, pb);
    k += pb;
    if (extra_len) {
        d[k++] = extra_type;
        memcpy(d + k, extra, extra_len);
        k += extra_len;
    } else {
        uint32_t r = rnd(n);
        d[k++] = 0xFF;   /* tipo de relleno, y 4 bytes al azar para que el hash del paquete sea único */
        memcpy(d + k, &r, 4);
        k += 4;
    }
    memset(p, 0, sizeof(*p));
    p->header = (uint8_t)(MC_PT_PATH << 2);
    p->payload[0] = dest_hash;
    p->payload[1] = n->pub[0];
    p->payload_len = (uint8_t)(2 + mc_encrypt_then_mac(secret, p->payload + 2, d, k));
    return 0;
}

static void make_ack(pkt_t *p, const uint8_t *ack, size_t len)
{
    memset(p, 0, sizeof(*p));
    p->header = (uint8_t)(MC_PT_ACK << 2);
    memcpy(p->payload, ack, len);
    p->payload_len = (uint8_t)len;
}

/* ------------------------------------------------------------------ retransmitir (Mesh::routeRecvPacket) */
static void forward_flood(mc_t *n, pkt_t *p)
{
    uint8_t c = hash_count(p->path_len), hs = hash_size(p->path_len);
    uint8_t max = ptype(p) == MC_PT_ADVERT ? ADVERT_FLOOD_MAX : n->flood_max;
    if (n->role != MC_ROLE_REPEATER || !is_flood(p) || p->no_retransmit || (c + 1u) * hs > MC_MAX_PATH || c >= max)
        return;
    memcpy(p->path + c * hs, n->pub, hs);
    p->path_len = (uint8_t)((p->path_len & 0xC0) | (c + 1));
    uint32_t t = mc_time_on_air_ms(n, path_bytes(p->path_len) + p->payload_len + 2) * TX_DELAY_FACTOR_X10 / 10;
    txq_add(n, p, (uint8_t)(c + 1), rnd_range(n, 0, 5 * t + 1), 0);
}

static void forward_direct(mc_t *n, pkt_t *p)
{
    uint8_t hs = hash_size(p->path_len), c = hash_count(p->path_len);
    memmove(p->path, p->path + hs, (size_t)(c - 1) * hs);   /* removeSelfFromPath */
    p->path_len = (uint8_t)((p->path_len & 0xC0) | (c - 1));
    uint32_t t = mc_time_on_air_ms(n, path_bytes(p->path_len) + p->payload_len + 2) * DIRECT_DELAY_FACTOR_X10 / 10;
    txq_add(n, p, 0, rnd_range(n, 0, 5 * t + 1), 0);
}

/* ------------------------------------------------------------------ envíos propios con confirmación */
static void ack_event(mc_t *n, int i, uint8_t error, uint8_t implicit)
{
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = MC_EV_ACK;
    ev.u.ack.id = n->rel[i].id;
    ev.u.ack.error = error;
    ev.u.ack.implicit = implicit;
    ev.u.ack.rtt_ms = now(n) - n->rel[i].sent_ms;
    ev.u.ack.contact = n->rel[i].contact;
    n->rel[i].used = 0;
    emit(n, &ev);
}

static int process_ack(mc_t *n, const uint8_t *crc)
{
    for (int i = 0; i < MC_RELIABLE; i++)
        if (n->rel[i].used && n->rel[i].kind == REL_DIRECT && memcmp(&n->rel[i].ack, crc, 4) == 0) {
            ack_event(n, i, MC_ACK_OK, 0);
            return 1;
        }
    return 0;
}

/* BaseChatMesh::composeMsgPacket + sendMessage: un intento del directo rel[i] */
static int direct_attempt(mc_t *n, int i)
{
    mc_contact_t *c = &n->contacts[n->rel[i].contact];
    const uint8_t *sec = c->used ? contact_secret(n, c) : 0;
    if (!sec)
        return -1;
    uint8_t d[5 + MC_MAX_TEXT + 2], h[32];
    size_t tl = n->rel[i].len, len;
    uint8_t attempt = n->rel[i].attempt;
    memcpy(d, &n->rel[i].sender_time, 4);   /* little-endian en el host (como MeshCore) */
    d[4] = attempt & 3;
    memcpy(d + 5, n->rel[i].data, tl);
    nc_sha256_t s;
    nc_sha256_init(&s);
    nc_sha256_update(&s, d, 5 + tl);
    nc_sha256_update(&s, n->pub, MC_PUB_KEY);
    nc_sha256_final(&s, h);
    memcpy(&n->rel[i].ack, h, 4);
    len = 5 + tl;
    if (attempt > 3) {
        d[len++] = 0;
        d[len++] = attempt;
    }
    pkt_t p;
    if (make_datagram(n, &p, MC_PT_TXT_MSG, c, sec, d, len))
        return -1;
    uint32_t t = mc_time_on_air_ms(n, 2u + p.payload_len + path_bytes(c->out_path_len == MC_PATH_UNKNOWN ? 0 : c->out_path_len));
    int r;
    if (c->out_path_len == MC_PATH_UNKNOWN) {
        r = send_flood(n, &p, 0, n->rel[i].id);
        n->rel[i].timeout_ms = SEND_TIMEOUT_BASE + FLOOD_TIMEOUT_FACTOR * t;
    } else {
        r = send_direct(n, &p, c->out_path, c->out_path_len, 0, n->rel[i].id);
        n->rel[i].timeout_ms = SEND_TIMEOUT_BASE + (t * DIRECT_PERHOP_FACTOR + DIRECT_PERHOP_EXTRA) *
                                                       (hash_count(c->out_path_len) + 1u);
    }
    n->rel[i].sent_ms = now(n);
    n->rel[i].waiting = 1;
    return r;
}

static int rel_alloc(mc_t *n)
{
    for (int i = 0; i < MC_RELIABLE; i++)
        if (!n->rel[i].used) {
            memset(&n->rel[i], 0, sizeof(n->rel[i]));
            uint32_t id;
            do
                id = rnd(n);
            while (!id);
            n->rel[i].id = id;
            n->rel[i].used = 1;
            n->rel[i].contact = n->rel[i].channel = -1;
            return i;
        }
    return -1;
}

uint32_t mc_send_text(mc_t *n, int contact, const char *text, uint8_t *err)
{
    uint8_t e = 0;
    size_t tl = strlen(text);
    int i = -1;
    if (!mc_contact(n, contact))
        e = MC_ERR_UNKNOWN_CONTACT;
    else if (!n->configured)
        e = MC_ERR_NO_ROUTE;
    else if (tl == 0 || tl > MC_MAX_TEXT)
        e = MC_ERR_TOO_LARGE;
    else if (!contact_secret(n, &n->contacts[contact]))
        e = MC_ERR_UNKNOWN_CONTACT;
    else if ((i = rel_alloc(n)) < 0)
        e = MC_ERR_QUEUE_FULL;
    if (e) {
        if (err)
            *err = e;
        return 0;
    }
    n->rel[i].kind = REL_DIRECT;
    n->rel[i].contact = contact;
    n->rel[i].tries = ATTEMPTS;
    n->rel[i].sender_time = unix_unique(n);
    n->rel[i].len = (uint8_t)tl;
    memcpy(n->rel[i].data, text, tl);
    n->rel[i].tries--;
    if (direct_attempt(n, i)) {
        n->rel[i].used = 0;
        if (err)
            *err = MC_ERR_QUEUE_FULL;
        return 0;
    }
    return n->rel[i].id;
}

static uint32_t send_group(mc_t *n, uint8_t ch, uint8_t type, const uint8_t *d, size_t len, uint8_t want_ack,
                           uint8_t *err)
{
    uint8_t e = 0;
    if (ch >= MC_MAX_CHANNELS || !n->ch[ch].keylen)
        e = MC_ERR_NO_CHANNEL;
    else if (!n->configured)
        e = MC_ERR_NO_ROUTE;
    else if (len + 1 + MC_MAC + MC_BLOCK - 1 > MC_MAX_PAYLOAD)
        e = MC_ERR_TOO_LARGE;
    if (e) {
        if (err)
            *err = e;
        return 0;
    }
    pkt_t p;
    memset(&p, 0, sizeof(p));
    p.header = (uint8_t)(type << 2);
    p.payload[0] = n->ch[ch].hash;
    p.payload_len = (uint8_t)(1 + mc_encrypt_then_mac(n->ch[ch].secret, p.payload + 1, d, len));
    int i = rel_alloc(n);
    uint32_t id = i >= 0 ? n->rel[i].id : (rnd(n) | 1);
    if (i >= 0 && !want_ack)
        n->rel[i].used = 0;
    if (send_flood(n, &p, 0, id)) {
        if (i >= 0)
            n->rel[i].used = 0;
        if (err)
            *err = MC_ERR_QUEUE_FULL;
        return 0;
    }
    if (i >= 0 && want_ack) {   /* ACK implícito: oír a un repetidor reenviarlo */
        n->rel[i].kind = REL_CHANNEL;
        n->rel[i].channel = ch;
        n->rel[i].tries = ATTEMPTS - 1;
        pkt_hash(&p, n->rel[i].hash);
        n->rel[i].len = (uint8_t)pkt_build(&p, n->rel[i].data);
        n->rel[i].sent_ms = now(n);
        n->rel[i].waiting = 1;
        n->rel[i].timeout_ms = SEND_TIMEOUT_BASE + FLOOD_TIMEOUT_FACTOR * mc_time_on_air_ms(n, n->rel[i].len);
    }
    return id;
}

uint32_t mc_send_channel_text(mc_t *n, uint8_t ch, const char *text, uint8_t want_ack, uint8_t *err)
{
    uint8_t d[5 + MC_MAX_TEXT + 1];
    uint32_t ts = unix_unique(n);
    size_t pre, tl = strlen(text);
    memcpy(d, &ts, 4);
    d[4] = TXT_TYPE_PLAIN;
    pre = (size_t)snprintf((char *)d + 5, MC_MAX_TEXT + 1, "%s: ", n->name);
    if (pre > MC_MAX_TEXT)
        pre = MC_MAX_TEXT;
    if (tl + pre > MC_MAX_TEXT) {
        if (err)
            *err = MC_ERR_TOO_LARGE;
        return 0;
    }
    memcpy(d + 5 + pre, text, tl);
    return send_group(n, ch, MC_PT_GRP_TXT, d, 5 + pre + tl, want_ack, err);
}

uint32_t mc_send_channel_data(mc_t *n, uint8_t ch, uint16_t data_type, const uint8_t *data, size_t len,
                              uint8_t want_ack, uint8_t *err)
{
    uint8_t d[3 + MC_MAX_PAYLOAD];
    if (len > MC_MAX_PAYLOAD - MC_BLOCK - 3 || data_type == 0) {   /* MAX_GROUP_DATA_LENGTH; 0 está reservado */
        if (err)
            *err = MC_ERR_TOO_LARGE;
        return 0;
    }
    d[0] = (uint8_t)data_type;
    d[1] = (uint8_t)(data_type >> 8);
    d[2] = (uint8_t)len;
    memcpy(d + 3, data, len);
    return send_group(n, ch, MC_PT_GRP_DATA, d, 3 + len, want_ack, err);
}

/* ------------------------------------------------------------------ anuncios */
static size_t advert_appdata(const mc_t *n, uint8_t out[32])
{
    size_t i = 1, nl;
    out[0] = n->role == MC_ROLE_REPEATER ? MC_ADV_REPEATER : MC_ADV_CHAT;
    if (n->has_pos) {
        out[0] |= 0x10;
        memcpy(out + i, &n->lat, 4);
        memcpy(out + i + 4, &n->lon, 4);
        i += 8;
    }
    nl = strlen(n->name);
    if (nl > 32 - i)
        nl = 32 - i;
    while (nl > 0 && ((uint8_t)n->name[nl] & 0xC0) == 0x80)   /* no cortar un carácter UTF-8 por la mitad */
        nl--;
    if (nl) {
        out[0] |= 0x80;
        memcpy(out + i, n->name, nl);
        i += nl;
    }
    return i;
}

int mc_send_advert(mc_t *n, uint8_t flood)
{
    if (!n->has_keys || !n->configured)
        return -1;
    pkt_t p;
    uint8_t ad[32], msg[MC_PUB_KEY + 4 + 32];
    size_t al = advert_appdata(n, ad);
    uint32_t ts = unix_unique(n);
    memset(&p, 0, sizeof(p));
    p.header = (uint8_t)(MC_PT_ADVERT << 2);
    memcpy(p.payload, n->pub, MC_PUB_KEY);
    memcpy(p.payload + 32, &ts, 4);
    memcpy(p.payload + 100, ad, al);
    memcpy(msg, n->pub, 32);
    memcpy(msg + 32, &ts, 4);
    memcpy(msg + 36, ad, al);
    mc_ed25519_sign(p.payload + 36, msg, 36 + al, n->pub, n->prv);
    p.payload_len = (uint8_t)(100 + al);
    n->advert_ms = now(n);
    return flood ? send_flood(n, &p, 0, 0) : send_zero_hop(n, &p, 0);
}

/* ------------------------------------------------------------------ recepción */
static void fill_pkt(mc_pkt_t *o, const pkt_t *p, const uint8_t *raw, size_t raw_len, int16_t rssi, float snr,
                     const uint8_t h[8])
{
    memset(o, 0, sizeof(*o));
    o->route = route(p);
    o->type = ptype(p);
    o->hops = is_flood(p) ? hash_count(p->path_len) : 0xFF;
    o->path_len = p->path_len;
    o->path = p->path;
    o->rssi = rssi;
    o->snr = snr;
    memcpy(o->hash, h, 8);
    o->contact = o->channel = -1;
    o->raw = raw;
    o->raw_len = (uint8_t)raw_len;
}

static void handle_advert(mc_t *n, pkt_t *p, mc_pkt_t *info)
{
    const uint8_t *pl = p->payload;
    if (p->payload_len < 100 || memcmp(pl, n->pub, MC_PUB_KEY) == 0)
        return;
    size_t al = p->payload_len - 100u;
    if (al > 32)
        al = 32;   /* MAX_ADVERT_DATA_SIZE */
    uint8_t msg[MC_PUB_KEY + 4 + 32];
    memcpy(msg, pl, 36);
    memcpy(msg + 36, pl + 100, al);
    if (!mc_ed25519_verify(pl + 36, msg, 36 + al, pl)) {
        logf_(n, "anuncio con firma falsa: se descarta");
        p->no_retransmit = 1;
        return;
    }
    uint32_t ts;
    memcpy(&ts, pl + 32, 4);
    /* AdvertDataParser */
    const uint8_t *ad = pl + 100;
    if (al < 1)
        return;
    uint8_t fl = ad[0];
    size_t i = 1;
    int32_t lat = 0, lon = 0;
    if (fl & 0x10) {
        if (al < i + 8)
            return;
        memcpy(&lat, ad + i, 4);
        memcpy(&lon, ad + i + 4, 4);
        i += 8;
    }
    if (fl & 0x20)
        i += 2;
    if (fl & 0x40)
        i += 2;
    if (!(fl & 0x80) || i >= al)
        return;   /* sin nombre: MeshCore no lo acepta */
    char name[MC_NAME];
    size_t nl = al - i < MC_NAME - 1 ? al - i : MC_NAME - 1;
    memcpy(name, ad + i, nl);
    name[nl] = 0;

    int idx = mc_contact_by_pub(n, pl, MC_PUB_KEY), is_new = 0;
    if (idx >= 0 && ts <= n->contacts[idx].last_advert) {
        logf_(n, "anuncio repetido o antiguo de %s: se ignora", n->contacts[idx].name);
        return;
    }
    if (idx < 0) {
        idx = contact_alloc(n);
        if (idx >= 0) {
            memset(&n->contacts[idx], 0, sizeof(n->contacts[idx]));
            memcpy(n->contacts[idx].pub, pl, MC_PUB_KEY);
            n->contacts[idx].out_path_len = MC_PATH_UNKNOWN;
            n->contacts[idx].used = 1;
            is_new = 1;
        }
    }
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = MC_EV_ADVERT;
    ev.pkt = *info;
    ev.pkt.sender_time = ts;
    ev.u.advert.contact = idx;
    ev.u.advert.is_new = (uint8_t)is_new;
    if (idx >= 0) {
        mc_contact_t *c = &n->contacts[idx];
        snprintf(c->name, sizeof(c->name), "%s", name);
        c->type = fl & 15;
        if (fl & 0x10) {
            c->lat = lat;
            c->lon = lon;
        }
        c->last_advert = ts;
        c->lastmod = unix_now(n);
        c->heard_ms = now(n);
        c->snr = info->snr;
        c->rssi = info->rssi;
        c->hops = is_flood(p) ? hash_count(p->path_len) : 0;
        ev.pkt.contact = idx;
        ev.u.advert.c = c;
    } else {
        static mc_contact_t tmp;   /* tabla llena de favoritos: se avisa igual */
        memset(&tmp, 0, sizeof(tmp));
        memcpy(tmp.pub, pl, MC_PUB_KEY);
        snprintf(tmp.name, sizeof(tmp.name), "%s", name);
        tmp.type = fl & 15;
        tmp.last_advert = ts;
        tmp.lat = lat;
        tmp.lon = lon;
        ev.u.advert.c = &tmp;
    }
    emit(n, &ev);
}

static int recent_dup(mc_t *n, const uint8_t *pub, uint32_t ts, const char *text)
{
    uint32_t h = 5381;
    for (const char *s = text; *s; s++)
        h = h * 33 + (uint8_t)*s;
    for (int i = 0; i < 16; i++)
        if (n->recent[i].time == ts && n->recent[i].texthash == h && memcmp(n->recent[i].pub0, pub, 4) == 0)
            return 1;
    memcpy(n->recent[n->recent_pos].pub0, pub, 4);
    n->recent[n->recent_pos].time = ts;
    n->recent[n->recent_pos].texthash = h;
    n->recent_pos = (uint8_t)((n->recent_pos + 1) % 16);
    return 0;
}

/* BaseChatMesh::onPeerDataRecv (TXT_MSG) */
static void handle_txt(mc_t *n, pkt_t *p, mc_pkt_t *info, int ci, const uint8_t *secret, uint8_t *d, size_t len)
{
    mc_contact_t *c = &n->contacts[ci];
    if (len <= 5)
        return;
    uint32_t ts;
    memcpy(&ts, d, 4);
    uint8_t flags = d[4] >> 2;
    d[len] = 0;
    size_t ofs = flags == TXT_TYPE_SIGNED ? 9 : 5;
    if (len < ofs || (flags != TXT_TYPE_PLAIN && flags != TXT_TYPE_SIGNED))
        return;   /* órdenes de consola: no son para nuestras apps */
    const char *text = (const char *)d + ofs;
    size_t tl = strlen(text);
    c->heard_ms = now(n);
    if (!recent_dup(n, c->pub, ts, text)) {
        mc_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = MC_EV_TEXT;
        ev.pkt = *info;
        ev.pkt.contact = ci;
        ev.pkt.sender_time = ts;
        ev.u.text = text;
        emit(n, &ev);
    }
    /* ACK: SHA-256(hora | tipo | texto | clave del que envía)[0..4) (+ intento escondido + 1 byte al azar) */
    uint8_t ack[6], h[32];
    size_t acklen = 6;
    nc_sha256_t s;
    nc_sha256_init(&s);
    nc_sha256_update(&s, d, ofs + tl);
    nc_sha256_update(&s, flags == TXT_TYPE_SIGNED ? n->pub : c->pub, MC_PUB_KEY);
    nc_sha256_final(&s, h);
    memcpy(ack, h, 4);
    if (flags == TXT_TYPE_SIGNED)
        acklen = 4;
    else {
        ack[4] = ofs + tl + 1 < len ? d[ofs + tl + 1] : 0;
        ack[5] = (uint8_t)rnd(n);
    }
    pkt_t r;
    if (is_flood(p)) {
        if (!make_path_return(n, &r, c->pub[0], secret, p->path, p->path_len, MC_PT_ACK, ack, acklen))
            send_flood(n, &r, TXT_ACK_DELAY, 0);
    } else {
        make_ack(&r, ack, acklen);
        if (c->out_path_len == MC_PATH_UNKNOWN)
            send_flood(n, &r, TXT_ACK_DELAY, 0);
        else
            send_direct(n, &r, c->out_path, c->out_path_len, TXT_ACK_DELAY, 0);
    }
}

/* Mesh::onRecvPacket (PATH para nosotros) + BaseChatMesh::onContactPathRecv */
static void handle_path(mc_t *n, pkt_t *p, int ci, const uint8_t *secret, const uint8_t *d, size_t len)
{
    mc_contact_t *c = &n->contacts[ci];
    size_t k = 0;
    uint8_t pl = d[k++];
    if (!path_len_ok(pl) || k + path_bytes(pl) + 1 > len)
        return;
    const uint8_t *path = d + k;
    k += path_bytes(pl);
    uint8_t extra_type = d[k++] & 0x0F;
    const uint8_t *extra = d + k;
    size_t extra_len = len - k;
    c->out_path_len = pl;
    memcpy(c->out_path, path, path_bytes(pl));
    c->heard_ms = now(n);
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = MC_EV_PATH;
    ev.u.path.contact = ci;
    emit(n, &ev);
    if (extra_type == MC_PT_ACK && extra_len >= 4)
        process_ack(n, extra);
    if (is_flood(p)) {   /* camino recíproco, ya en directo */
        pkt_t r;
        if (!make_path_return(n, &r, c->pub[0], secret, p->path, p->path_len, 0, 0, 0))
            send_direct(n, &r, c->out_path, c->out_path_len, PATH_RECIPROCAL_DELAY, 0);
    }
}

static void handle_group(mc_t *n, pkt_t *p, mc_pkt_t *info)
{
    uint8_t d[MC_MAX_PAYLOAD + 1];
    if (p->payload_len <= 1 + MC_MAC)
        return;
    for (int ch = 0; ch < MC_MAX_CHANNELS; ch++) {
        if (!n->ch[ch].keylen || n->ch[ch].hash != p->payload[0])
            continue;
        size_t len = mc_mac_then_decrypt(n->ch[ch].secret, d, p->payload + 1, p->payload_len - 1u);
        if (!len)
            continue;
        mc_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.pkt = *info;
        ev.pkt.channel = ch;
        if (ptype(p) == MC_PT_GRP_TXT) {
            if (len < 5 || (d[4] >> 2) != 0)
                return;
            memcpy(&ev.pkt.sender_time, d, 4);
            d[len] = 0;
            ev.type = MC_EV_TEXT;
            ev.u.text = (const char *)d + 5;
        } else {
            if (len < 3 || d[2] > len - 3)
                return;
            ev.type = MC_EV_DATA;
            ev.u.data.type = (uint16_t)(d[0] | (d[1] << 8));
            ev.u.data.data = d + 3;
            ev.u.data.len = d[2];
        }
        emit(n, &ev);
        return;
    }
}

static void handle_rx(mc_t *n, const uint8_t *fr, size_t flen)
{
    if (flen < 12 || flen - 12 > MP_MAX_LORA)
        return;
    int16_t rssi = (int16_t)mp_get16(fr);
    float snr = (int16_t)mp_get16(fr + 2) / 4.0f;
    const uint8_t *raw = fr + 12;
    size_t len = flen - 12;
    pkt_t p;
    if (pkt_parse(&p, raw, len))
        return;
    uint8_t h[8];
    pkt_hash(&p, h);
    mc_pkt_t info;
    fill_pkt(&info, &p, raw, len, rssi, snr, h);
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = MC_EV_PACKET;
    ev.pkt = info;
    emit(n, &ev);

    uint8_t t = ptype(&p);
    if (!is_flood(&p) && hash_count(p.path_len) > 0) {   /* en directo y todavía de camino */
        if (t == MC_PT_ACK && p.payload_len >= 4)
            process_ack(n, p.payload);   /* ACK que llega antes de terminar su camino */
        if (n->role == MC_ROLE_REPEATER && memcmp(p.path, n->pub, hash_size(p.path_len)) == 0 && !was_seen(n, h)) {
            mark_seen(n, h);
            if (t != MC_PT_TRACE && t != MC_PT_MULTIPART)
                forward_direct(n, &p);
        }
        return;
    }
    if (t == MC_PT_CONTROL || t == MC_PT_TRACE || t == MC_PT_RAW_CUSTOM || t == MC_PT_MULTIPART || t > MC_PT_CONTROL)
        return;   /* todavía no; tampoco se repiten (MeshCore no repite tipos desconocidos) */
    if (was_seen(n, h)) {
        for (int i = 0; i < MC_RELIABLE; i++)   /* nuestro mensaje de canal, reenviado por otro */
            if (n->rel[i].used && n->rel[i].kind == REL_CHANNEL && memcmp(n->rel[i].hash, h, 8) == 0)
                ack_event(n, i, MC_ACK_OK, 1);
        return;
    }
    mark_seen(n, h);
    if (is_flood(&p) && n->role == MC_ROLE_REPEATER && hash_count(p.path_len) >= n->flood_max)
        return;   /* isFloodHopLimitExceeded */

    switch (t) {
    case MC_PT_ACK:
        if (p.payload_len >= 4 && process_ack(n, p.payload))
            p.no_retransmit = 1;
        break;
    case MC_PT_ADVERT:
        handle_advert(n, &p, &info);
        break;
    case MC_PT_GRP_TXT:
    case MC_PT_GRP_DATA:
        handle_group(n, &p, &info);
        break;
    case MC_PT_TXT_MSG:
    case MC_PT_PATH:
    case MC_PT_REQ:
    case MC_PT_RESPONSE: {
        if (p.payload_len <= 2 + MC_MAC || !n->has_keys || p.payload[0] != n->pub[0])
            break;
        uint8_t d[MC_MAX_PAYLOAD + 1];
        for (int ci = 0; ci < MC_MAX_CONTACTS; ci++) {   /* todos los contactos con ese hash */
            mc_contact_t *c = &n->contacts[ci];
            if (!c->used || c->pub[0] != p.payload[1])
                continue;
            const uint8_t *sec = contact_secret(n, c);
            if (!sec)
                continue;
            size_t dl = mc_mac_then_decrypt(sec, d, p.payload + 2, p.payload_len - 2u);
            if (!dl)
                continue;
            info.contact = ci;
            if (t == MC_PT_TXT_MSG)
                handle_txt(n, &p, &info, ci, sec, d, dl);
            else if (t == MC_PT_PATH)
                handle_path(n, &p, ci, sec, d, dl);
            p.no_retransmit = 1;   /* era para nosotros */
            break;
        }
        break;
    }
    case MC_PT_ANON_REQ:
        break;   /* sólo se repite */
    default:
        return;
    }
    forward_flood(n, &p);
}

/* ------------------------------------------------------------------ módem */
static void modem_configure(mc_t *n)
{
    n->preamble = n->sf <= 8 ? 32 : 16;   /* RadioLibWrapper::preambleLengthForSF */
    mp_config_t c = {n->freq_hz, n->bw_hz, n->sf, n->cr, SYNC_WORD, n->preamble, n->power_dbm};
    uint8_t b[MP_CONFIG_LEN];
    mp_config_pack(&c, b);
    n->configured = 0;
    send_modem(n, MP_CONFIG, b, sizeof(b));
}

static void modem_lost(mc_t *n, const char *why)
{
    logf_(n, "módem perdido (%s): se vuelve a saludar", why);
    n->modem_ok = 0;
    n->configured = 0;
    for (int i = 0; i < MC_TXQ; i++)
        n->txq[i].in_modem = 0;   /* se vuelven a mandar cuando conteste */
}

static void handle_frame(mc_t *n, uint8_t type, const uint8_t *p, size_t len)
{
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    n->last_frame_ms = now(n);
    switch (type) {
    case MP_INFO:
        if (len < 12)
            return;
        n->board = p[1];
        n->chip = p[2];
        n->modem_ok = 1;
        modem_configure(n);
        return;
    case MP_CONFIG_ACK:
        if (len < 10)
            return;
        if (p[0] != MP_OK) {
            ev.type = MC_EV_MODEM_ERROR;
            ev.u.text = p[0] == MP_ERR_BAND ? "frecuencia fuera de las sub-bandas permitidas" : "parámetros de radio no válidos";
            emit(n, &ev);
            return;
        }
        n->configured = 1;
        n->slot_ms = mp_get16(p + 2);
        ev.type = MC_EV_READY;
        ev.u.ready.my_id = mc_short_id(n->pub);
        ev.u.ready.board = n->board;
        ev.u.ready.chip = n->chip;
        ev.u.ready.power = (int8_t)p[1];
        ev.u.ready.freq_hz = n->freq_hz;
        emit(n, &ev);
        /* anuncio inicial por inundación, tras una espera al azar (que no se presenten todos a la vez) */
        n->advert_pending = 1;
        n->advert_due_ms = now(n) + rnd_range(n, 2000, 15000);
        txq_dispatch(n);
        return;
    case MP_RX:
        handle_rx(n, p, len);
        txq_dispatch(n);
        return;
    case MP_TX_RESULT: {
        if (len < 5)
            return;
        uint16_t txid = mp_get16(p);
        if (p[2] == MP_TX_NOT_CONFIGURED) {
            modem_lost(n, "sin configurar");
            return;
        }
        for (int i = 0; i < MC_TXQ; i++)
            if (n->txq[i].used && n->txq[i].in_modem && n->txq[i].txid == txid) {
                n->txq[i].used = 0;
                uint32_t own = n->txq[i].own_id;
                if (own) {
                    ev.type = MC_EV_TX_RESULT;
                    ev.u.tx.id = own;
                    ev.u.tx.status = p[2];
                    ev.u.tx.toa_ms = mp_get16(p + 3);
                    emit(n, &ev);
                    if (p[2] == MP_TX_DUTY)
                        for (int k = 0; k < MC_RELIABLE; k++)
                            if (n->rel[k].used && n->rel[k].id == own)
                                ack_event(n, k, MC_ERR_DUTY_CYCLE, 0);
                }
                for (int k = 0; k < MC_RELIABLE; k++)   /* el plazo de confirmación cuenta desde que sale */
                    if (n->rel[k].used && n->rel[k].id == own && n->rel[k].waiting)
                        n->rel[k].sent_ms = now(n);
            }
        txq_dispatch(n);
        return;
    }
    case MP_STATUS:
        if (len < MP_STATUS_LEN)
            return;
        ev.type = MC_EV_STATUS;
        mp_status_unpack(p, &ev.u.status);
        emit(n, &ev);
        return;
    case MP_LOG:
        if (len >= 1) {
            char t[128];
            size_t l = len - 1 < sizeof(t) - 1 ? len - 1 : sizeof(t) - 1;
            memcpy(t, p + 1, l);
            t[l] = 0;
            logf_(n, "módem: %s", t);
        }
        return;
    default:
        return;
    }
}

void mc_feed(mc_t *n, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        uint8_t type, seq;
        const uint8_t *p;
        size_t l;
        if (mp_reader_push(&n->rd, buf[i], &type, &seq, &p, &l))
            handle_frame(n, type, p, l);
    }
}

void mc_request_status(mc_t *n) { send_modem(n, MP_STATUS_REQ, 0, 0); }

void mc_tick(mc_t *n)
{
    uint32_t t = now(n);
    if (!n->modem_ok) {
        if (t - n->hello_ms >= HELLO_RETRY_MS) {
            uint8_t v = MP_VERSION;
            n->hello_ms = t;
            send_modem(n, MP_HELLO, &v, 1);
        }
        return;
    }
    if (t - n->last_frame_ms >= MODEM_SILENT_MS) {
        modem_lost(n, "no contesta");
        return;
    }
    if (t - n->status_ms >= STATUS_EVERY_MS) {
        n->status_ms = t;
        mc_request_status(n);
    }
    if (!n->configured)
        return;
    for (int i = 0; i < MC_TXQ; i++)
        if (n->txq[i].used && n->txq[i].in_modem && t - n->txq[i].due_ms > MODEM_TX_GIVEUP_MS) {
            logf_(n, "el módem no ha contestado a un envío: se da por perdido");
            n->txq[i].used = 0;
        }
    if (n->advert_pending && (int32_t)(t - n->advert_due_ms) >= 0) {
        n->advert_pending = 0;
        mc_send_advert(n, 1);
    } else if (n->advert_interval_s && t - n->advert_ms >= n->advert_interval_s * 1000u && !n->advert_pending) {
        mc_send_advert(n, 1);
    }
    /* plazos de los envíos con confirmación */
    for (int i = 0; i < MC_RELIABLE; i++) {
        if (!n->rel[i].used || !n->rel[i].waiting || t - n->rel[i].sent_ms < n->rel[i].timeout_ms)
            continue;
        int still_queued = 0;
        for (int k = 0; k < MC_TXQ; k++)
            if (n->txq[k].used && n->txq[k].own_id == n->rel[i].id)
                still_queued = 1;
        if (still_queued) {   /* todavía no ha salido (cola, canal ocupado): el plazo empieza al salir */
            n->rel[i].sent_ms = t;
            continue;
        }
        if (!n->rel[i].tries) {
            ack_event(n, i, MC_ERR_MAX_RETRANSMIT, 0);
            continue;
        }
        n->rel[i].tries--;
        n->rel[i].attempt++;
        if (n->rel[i].kind == REL_DIRECT) {
            mc_contact_t *c = &n->contacts[n->rel[i].contact];
            if (n->rel[i].tries == 0 && c->out_path_len != MC_PATH_UNKNOWN) {
                logf_(n, "%s no contesta por su camino: se vuelve a inundar", c->name);
                c->out_path_len = MC_PATH_UNKNOWN;   /* como la app de MeshCore: RESET_PATH */
                mc_event_t ev;
                memset(&ev, 0, sizeof(ev));
                ev.type = MC_EV_PATH;
                ev.u.path.contact = n->rel[i].contact;
                emit(n, &ev);
            }
            logf_(n, "reintento %u del directo a %s", n->rel[i].attempt, c->name);
            if (direct_attempt(n, i))
                ack_event(n, i, MC_ERR_QUEUE_FULL, 0);
        } else {
            pkt_t p;
            if (pkt_parse(&p, n->rel[i].data, n->rel[i].len) == 0 && txq_add(n, &p, 1, 0, n->rel[i].id) == 0)
                n->rel[i].sent_ms = t;
            else
                ack_event(n, i, MC_ERR_QUEUE_FULL, 0);
        }
    }
    txq_dispatch(n);
}

/* ------------------------------------------------------------------ configuración */
void mc_init(mc_t *n, const mc_io_t *io)
{
    memset(n, 0, sizeof(*n));
    n->io = *io;
    mp_reader_init(&n->rd);
    mc_set_radio(n, 869618000, 62500, 8, 5, 14);
    n->flood_max = 64;
    n->advert_interval_s = 12 * 3600;
    snprintf(n->name, sizeof(n->name), "nodo");
    mc_set_channel(n, 0, "Public", PUBLIC_PSK, 16);
    n->hello_ms = now(n) - HELLO_RETRY_MS;
}

void mc_set_radio(mc_t *n, uint32_t freq_hz, uint32_t bw_hz, uint8_t sf, uint8_t cr, int8_t power_dbm)
{
    n->freq_hz = freq_hz;
    n->bw_hz = bw_hz;
    n->sf = sf;
    n->cr = cr;
    n->power_dbm = power_dbm;
    n->preamble = sf <= 8 ? 32 : 16;
    if (n->modem_ok)
        modem_configure(n);
}

void mc_set_role(mc_t *n, mc_role_t role) { n->role = role; }

void mc_set_name(mc_t *n, const char *name) { snprintf(n->name, sizeof(n->name), "%s", name); }

void mc_set_position(mc_t *n, int32_t lat_e6, int32_t lon_e6, uint8_t has)
{
    n->lat = lat_e6;
    n->lon = lon_e6;
    n->has_pos = has;
}

void mc_set_identity(mc_t *n, const uint8_t prv[MC_PRV_KEY])
{
    memcpy(n->prv, prv, MC_PRV_KEY);
    mc_ed25519_derive_pub(prv, n->pub);
    n->has_keys = 1;
    for (int i = 0; i < MC_MAX_CONTACTS; i++)
        n->contacts[i].has_shared = 0;
}

int mc_set_channel(mc_t *n, uint8_t idx, const char *name, const uint8_t *key, size_t keylen)
{
    if (idx >= MC_MAX_CHANNELS || (keylen != 16 && keylen != 32))
        return -1;
    mc_channel_t *c = &n->ch[idx];
    snprintf(c->name, sizeof(c->name), "%s", name);
    mc_channel_secret(key, keylen, c->secret);
    c->keylen = (uint8_t)keylen;
    c->hash = mc_channel_hash(key, keylen);
    return 0;
}

int mc_set_hashtag_channel(mc_t *n, uint8_t idx, const char *name)
{
    uint8_t k[16];
    if (!name || name[0] != '#')
        return -1;
    mc_hashtag_key(name, k);
    return mc_set_channel(n, idx, name, k, 16);
}

void mc_clear_channel(mc_t *n, uint8_t idx)
{
    if (idx < MC_MAX_CHANNELS)
        memset(&n->ch[idx], 0, sizeof(n->ch[idx]));
}
