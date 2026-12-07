/* NÚCLEO del nodo LoRa: protocolo Meshtastic sobre un módem tonto. Ver include/nucleo.h. GPL-3.0-or-later.
 * Referencia: firmware Meshtastic 2.8.4 (src/mesh/RadioInterface.*, Channels.cpp, CryptoEngine.cpp, MeshRadio.h). */
#include "nucleo.h"
#include "pb.h"
#include "aes_ctr.h"
#include "nucleo_cripto.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#define HDR 16
#define PORT_TRACEROUTE 70
#define CW_MIN 3
#define CW_MAX 8
#define SYNC_WORD 0x2B
#define PREAMBLE 16
#define SEEN_TTL_MS (10UL * 60 * 1000)
#define NODEINFO_EVERY_MS (3UL * 3600 * 1000)
#define HELLO_RETRY_MS 2000
#define STATUS_EVERY_MS 30000
#define MODEM_SILENT_MS 65000   /* sin respuesta del módem: se da por perdido y se vuelve a saludar */
#define RELIABLE_RETX_BCAST 3   /* NextHopRouter: NUM_RELIABLE_RETX (intentos en total, difusión) */
#define RELIABLE_RETX_UNICAST 5 /* NUM_RELIABLE_UNICAST_ATTEMPTS */
#define PROCESSING_TIME_MS 4500 /* RadioInterface::PROCESSING_TIME_MSEC */
#define NODEINFO_REPLY_MIN_MS 60000

static const uint8_t DEFAULT_PSK[16] = {0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59,
                                        0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01};

/* ------------------------------------------------------------------ utilidades */
uint32_t nucleo_djb2(const char *s)
{
    uint32_t h = 5381;
    while (*s)
        h = ((h << 5) + h) + (uint8_t)*s++;
    return h;
}

const char *nucleo_preset_name(nucleo_preset_t p)
{
    switch (p) {
    case NUCLEO_LONG_SLOW: return "LongSlow";
    case NUCLEO_MEDIUM_SLOW: return "MediumSlow";
    case NUCLEO_MEDIUM_FAST: return "MediumFast";
    case NUCLEO_SHORT_SLOW: return "ShortSlow";
    case NUCLEO_SHORT_FAST: return "ShortFast";
    case NUCLEO_LONG_MODERATE: return "LongMod";
    case NUCLEO_SHORT_TURBO: return "ShortTurbo";
    default: return "LongFast";
    }
}

static void preset_params(nucleo_preset_t p, uint32_t *bw_hz, uint8_t *sf, uint8_t *cr)
{
    switch (p) {
    case NUCLEO_SHORT_TURBO: *bw_hz = 500000; *sf = 7; *cr = 5; break;
    case NUCLEO_SHORT_FAST: *bw_hz = 250000; *sf = 7; *cr = 5; break;
    case NUCLEO_SHORT_SLOW: *bw_hz = 250000; *sf = 8; *cr = 5; break;
    case NUCLEO_MEDIUM_FAST: *bw_hz = 250000; *sf = 9; *cr = 5; break;
    case NUCLEO_MEDIUM_SLOW: *bw_hz = 250000; *sf = 10; *cr = 5; break;
    case NUCLEO_LONG_MODERATE: *bw_hz = 125000; *sf = 11; *cr = 8; break;
    case NUCLEO_LONG_SLOW: *bw_hz = 125000; *sf = 12; *cr = 8; break;
    default: *bw_hz = 250000; *sf = 11; *cr = 5; break;   /* LONG_FAST */
    }
}

uint32_t nucleo_time_on_air_ms(uint8_t sf, uint32_t bw_hz, uint8_t cr, uint16_t preamble, size_t len)
{
    /* Semtech AN1200.13, igual que RadioInterface::computeTimeOnAirMsec */
    float tsym = (float)(1UL << sf) / (float)bw_hz;
    int ldo = tsym > 16e-3f;
    float num = 8.0f * len - 4.0f * sf + 28 + 16;
    float den = 4.0f * (sf - 2 * ldo);
    float blocks = num / den;
    long b = (long)blocks;
    if ((float)b < blocks)
        b++;
    if (b < 0)
        b = 0;
    float nsym = 8 + (float)b * cr;
    return (uint32_t)(((preamble + 4.25f) * tsym + nsym * tsym) * 1000.0f);
}

void nucleo_channel_crypt(const nucleo_channel_t *c, uint32_t from, uint32_t id, uint8_t *buf, size_t len)
{
    uint8_t nonce[16] = {0};
    if (!c->keylen)
        return;
    /* nonce = id de paquete (64 bits LE) + nodo origen (32 bits LE) + 0 */
    for (int i = 0; i < 4; i++) {
        nonce[i] = (uint8_t)(id >> (8 * i));
        nonce[8 + i] = (uint8_t)(from >> (8 * i));
    }
    if (c->keylen == 32)
        nucleo_aes256_ctr(c->key, nonce, buf, len);
    else
        nucleo_aes128_ctr(c->key, nonce, buf, len);
}

static uint8_t xor_hash(const uint8_t *p, size_t n)
{
    uint8_t h = 0;
    while (n--)
        h ^= *p++;
    return h;
}

static const char *chan_name(const nucleo_t *n, uint8_t idx)
{
    return n->ch[idx].name[0] ? n->ch[idx].name : nucleo_preset_name(n->preset);
}

static void chan_rehash(nucleo_t *n, uint8_t idx)
{
    const char *nm = chan_name(n, idx);
    n->ch[idx].hash = xor_hash((const uint8_t *)nm, strlen(nm)) ^ xor_hash(n->ch[idx].key, n->ch[idx].keylen);
}

static void emit(nucleo_t *n, nucleo_event_t *ev)
{
    if (n->io.event)
        n->io.event(n->io.user, ev);
}

static void logf_(nucleo_t *n, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
static void logf_(nucleo_t *n, const char *fmt, ...)
{
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    nucleo_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = NUCLEO_EV_LOG;
    ev.u.text = b;
    emit(n, &ev);
}

static uint32_t now(nucleo_t *n) { return n->io.now_ms(n->io.user); }

static void send_modem(nucleo_t *n, uint8_t type, const uint8_t *p, size_t len)
{
    uint8_t wire[MP_MAX_WIRE];
    size_t w = mp_frame_build(type, ++n->seq ? n->seq : ++n->seq, p, len, wire);
    if (w)
        n->io.write(n->io.user, wire, w);
}

/* ------------------------------------------------------------------ ocupación del canal (bloques de 10 s) */
static void util_add(nucleo_t *n, uint32_t ms)
{
    uint32_t blk = now(n) / 10000;
    while (n->util_block != blk) {
        n->util_block++;
        n->util_ms[n->util_block % 6] = 0;
        if (blk - n->util_block > 6)
            n->util_block = blk - 6;
    }
    n->util_ms[blk % 6] += ms;
}
float nucleo_channel_util(const nucleo_t *n)
{
    uint32_t s = 0;
    for (int i = 0; i < 6; i++)
        s += n->util_ms[i];
    return s / 600.0f;   /* ms en 60 s -> % */
}
static uint8_t map_cw(float x, float x0, float x1)
{
    if (x < x0) x = x0;
    if (x > x1) x = x1;
    return (uint8_t)(CW_MIN + (x - x0) * (CW_MAX - CW_MIN) / (x1 - x0));
}

/* ------------------------------------------------------------------ módem */
static void modem_configure(nucleo_t *n)
{
    uint32_t start, end;
    if (n->region == NUCLEO_EU_433) { start = 433000000; end = 434000000; }
    else { start = 869400000; end = 869650000; }
    preset_params(n->preset, &n->bw_hz, &n->sf, &n->cr);
    /* RadioInterface::applyModemConfig (perfil sin separación ni margen) */
    uint32_t slots = (uint32_t)(((end - start) + n->bw_hz / 2) / n->bw_hz);
    if (!slots) slots = 1;
    uint32_t slot = nucleo_djb2(chan_name(n, 0)) % slots;
    n->freq_hz = start + n->bw_hz / 2 + slot * n->bw_hz;
    mp_config_t c = {n->freq_hz, n->bw_hz, n->sf, n->cr, SYNC_WORD, PREAMBLE, n->power_dbm};
    uint8_t b[MP_CONFIG_LEN];
    mp_config_pack(&c, b);
    n->configured = 0;
    send_modem(n, MP_CONFIG, b, sizeof(b));
}

static uint16_t modem_tx(nucleo_t *n, const uint8_t *pkt, size_t len, uint16_t base_slots, uint16_t rand_slots)
{
    uint8_t b[6 + MP_MAX_LORA];
    uint16_t txid = ++n->next_txid ? n->next_txid : ++n->next_txid;
    mp_put16(b, txid);
    mp_put16(b + 2, base_slots);
    mp_put16(b + 4, rand_slots);
    memcpy(b + 6, pkt, len);
    send_modem(n, MP_TX, b, 6 + len);
    return txid;
}

/* ------------------------------------------------------------------ paquetes */
static void pend_set(nucleo_t *n, int i, uint16_t txid, uint32_t from, uint32_t id, uint8_t own)
{
    n->pend[i].txid = txid;
    n->pend[i].from = from;
    n->pend[i].id = id;
    n->pend[i].used = 1;
    n->pend[i].own = own;
}

static int seen_check_add(nucleo_t *n, uint32_t from, uint32_t id)
{
    uint32_t t = now(n);
    for (int i = 0; i < NUCLEO_SEEN; i++)
        if (n->seen[i].id == id && n->seen[i].from == from && t - n->seen[i].t < SEEN_TTL_MS)
            return 1;
    n->seen[n->seen_pos].from = from;
    n->seen[n->seen_pos].id = id;
    n->seen[n->seen_pos].t = t;
    n->seen_pos = (n->seen_pos + 1) % NUCLEO_SEEN;
    return 0;
}

static nucleo_node_t *node_get(nucleo_t *n, uint32_t num)
{
    nucleo_node_t *old = &n->nodes[0];
    for (int i = 0; i < NUCLEO_MAX_NODES; i++) {
        if (n->nodes[i].used && n->nodes[i].num == num)
            return &n->nodes[i];
        if (!n->nodes[i].used)
            old = &n->nodes[i];
        else if (old->used && n->nodes[i].last_heard_ms < old->last_heard_ms)
            old = &n->nodes[i];
    }
    memset(old, 0, sizeof(*old));
    old->used = 1;
    old->num = num;
    return old;
}

const nucleo_node_t *nucleo_node(const nucleo_t *n, uint32_t num)
{
    for (int i = 0; i < NUCLEO_MAX_NODES; i++)
        if (n->nodes[i].used && n->nodes[i].num == num)
            return &n->nodes[i];
    return 0;
}

/* Clave compartida con un nodo (se calcula una vez). 0 si no hay claves o la suya es débil. */
static const uint8_t *node_shared(nucleo_t *n, nucleo_node_t *nd)
{
    if (!n->has_keys || !nd || !nd->has_key)
        return 0;
    if (!nd->has_shared) {
        if (!nucleo_pki_shared(n->priv_key, nd->public_key, nd->shared))
            return 0;
        nd->has_shared = 1;
    }
    return nd->shared;
}

static nucleo_node_t *node_find(nucleo_t *n, uint32_t num)
{
    for (int i = 0; i < NUCLEO_MAX_NODES; i++)
        if (n->nodes[i].used && n->nodes[i].num == num)
            return &n->nodes[i];
    return 0;
}

/* Router::wouldEncryptWithPKC: directos propios, salvo los puertos que no tienen sentido con PKI */
static int wants_pki(const nucleo_t *n, uint32_t to, uint16_t port)
{
    return n->has_keys && to != NUCLEO_BROADCAST && to != n->my_num && port != PORT_TRACEROUTE &&
           port != PORT_NODEINFO && port != PORT_ROUTING && port != PORT_POSITION;
}

static uint16_t data_port(const uint8_t *d, size_t len)
{
    pb_in_t in = {d, d + len, 0};
    pb_field_t f;
    while (pb_next(&in, &f))
        if (f.field == 1 && f.wire == 0)
            return (uint16_t)f.v;
    return 0;
}

static void put_header(uint8_t *h, uint32_t to, uint32_t from, uint32_t id, uint8_t flags, uint8_t chash,
                       uint8_t next_hop, uint8_t relay)
{
    mp_put32(h, to);
    mp_put32(h + 4, from);
    mp_put32(h + 8, id);
    h[12] = flags;
    h[13] = chash;
    h[14] = next_hop;
    h[15] = relay;
}

/* Data { portnum=1, payload=2, want_response=3, dest=4, source=5, request_id=6, reply_id=7, ... } */
static int decode_data(const uint8_t *p, size_t len, nucleo_pkt_t *pk)
{
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    uint16_t port = 0;
    const uint8_t *pl = 0;
    size_t pll = 0;
    uint32_t req = 0, rep = 0;
    uint8_t wr = 0;
    while (pb_next(&in, &f)) {
        if (f.field == 1 && f.wire == 0) port = (uint16_t)f.v;
        else if (f.field == 2 && f.wire == 2) { pl = f.data; pll = f.len; }
        else if (f.field == 3 && f.wire == 0) wr = f.v != 0;
        else if (f.field == 6 && f.wire == 5) req = (uint32_t)f.v;
        else if (f.field == 7 && f.wire == 5) rep = (uint32_t)f.v;
    }
    if (in.err || !port)
        return 0;
    pk->portnum = port;
    pk->payload = pl;
    pk->len = (uint8_t)pll;
    pk->want_response = wr;
    pk->request_id = req;
    pk->reply_id = rep;
    pk->data = p;
    pk->data_len = (uint8_t)len;
    return 1;
}

static uint32_t send_encoded(nucleo_t *n, uint32_t to, uint8_t chidx, const uint8_t *data, size_t dlen, uint32_t id,
                             uint8_t want_ack, uint8_t hop_limit, uint8_t *err);

/* RoutingModule::getHopLimitForResponse */
static uint8_t response_hop_limit(const nucleo_t *n, const nucleo_pkt_t *pk)
{
    int used = (pk->hop_start && pk->hop_start >= pk->hop_limit) ? pk->hop_start - pk->hop_limit : -1;
    if (used >= 0) {
        if (used > n->hop_limit)
            return (uint8_t)used;
        if (used + 2 < n->hop_limit)
            return (uint8_t)(used + 2);
    }
    return n->hop_limit;
}

/* MeshModule::allocAckNak: Data { portnum = ROUTING, payload = Routing { error_reason = err }, request_id = id } */
static void send_routing(nucleo_t *n, uint32_t to, uint8_t ch, uint32_t request_id, uint8_t error, uint8_t hop_limit)
{
    /* campo 3 (varint): error_reason, se codifica aunque sea 0 (oneof). Si los dos tenemos claves, se añade la prueba
     * de entrega (Routing.ack_proof = 4, AckProof.h de la 2.8.4): HMAC sobre el Routing sin ese campo. */
    uint8_t routing[2 + 2 + NUCLEO_ACK_PROOF_LEN] = {0x18, error};
    size_t rlen = 2;
    const uint8_t *sh = node_shared(n, node_find(n, to));
    if (sh) {
        routing[2] = 0x22;
        routing[3] = NUCLEO_ACK_PROOF_LEN;
        nucleo_ack_proof(sh, n->my_num, to, request_id, routing, 2, routing + 4);
        rlen = 4 + NUCLEO_ACK_PROOF_LEN;
    }
    uint8_t d[40];
    pb_out_t o = {d, d + sizeof(d), 0};
    pb_varint(&o, 1, PORT_ROUTING);
    pb_bytes(&o, 2, routing, rlen);
    pb_fixed32(&o, 6, request_id);
    if (!o.err)
        send_encoded(n, to, ch, d, (size_t)(o.p - d), 0, 0, hop_limit, 0);
}

/* ------------------------------------------------------------------ envíos fiables (ReliableRouter) */
static uint32_t retx_ms(const nucleo_t *n, size_t len)
{
    /* RadioInterface::getRetransmissionMsec */
    uint32_t air = nucleo_time_on_air_ms(n->sf, n->bw_hz, n->cr, PREAMBLE, len);
    uint32_t cw = map_cw(nucleo_channel_util(n), 0, 100);
    return 2 * air + ((1u << cw) + 2 * CW_MAX + (1u << ((CW_MAX + CW_MIN) / 2))) * n->slot_ms + PROCESSING_TIME_MS;
}

static void ack_event(nucleo_t *n, uint32_t id, uint32_t from, uint8_t error, uint8_t local, uint8_t ch)
{
    nucleo_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = NUCLEO_EV_ACK;
    ev.u.ack.request_id = id;
    ev.u.ack.from = from;
    ev.u.ack.error = error;
    ev.u.ack.local = local;
    ev.u.ack.channel = ch;
    emit(n, &ev);
}

/* Quita el envío fiable con ese id. Devuelve 1 si estaba (y su canal en *ch). */
static int rel_stop(nucleo_t *n, uint32_t id, uint8_t *ch)
{
    for (int i = 0; i < NUCLEO_RELIABLE; i++)
        if (n->rel[i].used && n->rel[i].id == id) {
            n->rel[i].used = 0;
            if (ch) *ch = n->rel[i].ch;
            if (n->rel[i].waiting) {   /* un reintento esperando en el módem (p. ej. canal ocupado): ya no hace falta */
                uint8_t b[2];
                mp_put16(b, n->rel[i].txid);
                send_modem(n, MP_TX_CANCEL, b, 2);
            }
            return 1;
        }
    return 0;
}

int nucleo_tx_free(const nucleo_t *n)
{
    int k = 0;
    for (int i = 0; i < NUCLEO_RELIABLE; i++)
        k += !n->rel[i].used;
    return k;
}

static void handle_app(nucleo_t *n, nucleo_pkt_t *pk, nucleo_node_t *nd)
{
    nucleo_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.pkt = *pk;
    pb_in_t in = {pk->payload, pk->payload + pk->len, 0};
    pb_field_t f;
    switch (pk->portnum) {
    case PORT_TEXT: {
        char t[MP_MAX_LORA + 1];
        if (pk->len)
            memcpy(t, pk->payload, pk->len);
        t[pk->len] = 0;
        ev.type = NUCLEO_EV_TEXT;
        ev.u.text = t;
        emit(n, &ev);
        return;
    }
    case PORT_NODEINFO:   /* User { id=1, long_name=2, short_name=3, hw_model=5, public_key=8 } */
        ev.type = NUCLEO_EV_NODEINFO;
        while (pb_next(&in, &f)) {
            char *dst = 0;
            size_t cap = 0;
            if (f.field == 1 && f.wire == 2) { dst = ev.u.node.id; cap = sizeof(ev.u.node.id); }
            else if (f.field == 2 && f.wire == 2) { dst = ev.u.node.long_name; cap = sizeof(ev.u.node.long_name); }
            else if (f.field == 3 && f.wire == 2) { dst = ev.u.node.short_name; cap = sizeof(ev.u.node.short_name); }
            else if (f.field == 5 && f.wire == 0) ev.u.node.hw_model = (uint16_t)f.v;
            else if (f.field == 8 && f.wire == 2 && f.len == 32) {
                memcpy(ev.u.node.public_key, f.data, 32);
                ev.u.node.has_key = 1;
            }
            if (dst) {
                size_t l = f.len < cap - 1 ? f.len : cap - 1;
                memcpy(dst, f.data, l);
                dst[l] = 0;
            }
        }
        if (in.err)
            return;
        /* NodeDB::updateUser: si ya tenemos su clave, una NodeInfo con otra (o sin ella) no se acepta */
        if (nd->has_key && (!ev.u.node.has_key || memcmp(nd->public_key, ev.u.node.public_key, 32) != 0)) {
            ev.u.node.key_mismatch = 1;
            logf_(n, "clave pública distinta para !%08x: NodeInfo descartada", (unsigned)pk->from);
            emit(n, &ev);
            return;
        }
        if (!nd->has_key && ev.u.node.has_key) {
            memcpy(nd->public_key, ev.u.node.public_key, 32);
            nd->has_key = 1;
            nd->has_shared = 0;
        }
        memcpy(nd->long_name, ev.u.node.long_name, sizeof(nd->long_name));     /* mismo tamaño, ya terminadas en 0 */
        memcpy(nd->short_name, ev.u.node.short_name, sizeof(nd->short_name));
        nd->hw_model = ev.u.node.hw_model;
        nd->has_user = 1;
        emit(n, &ev);
        /* NodeInfoModule: si nos piden la nuestra, se contesta (con un mínimo entre respuestas) */
        if (pk->want_response && (pk->to == n->my_num || pk->to == NUCLEO_BROADCAST) &&
            now(n) - n->nodeinfo_reply_ms >= NODEINFO_REPLY_MIN_MS) {
            n->nodeinfo_reply_ms = now(n);
            nucleo_send_nodeinfo(n, pk->from, 0);
        }
        return;
    case PORT_POSITION:   /* Position { latitude_i=1 sfixed32, longitude_i=2 sfixed32, altitude=3, time=4 fixed32 } */
        ev.type = NUCLEO_EV_POSITION;
        while (pb_next(&in, &f)) {
            if (f.field == 1 && f.wire == 5) { ev.u.pos.lat_i = (int32_t)(uint32_t)f.v; ev.u.pos.has_latlon = 1; }
            else if (f.field == 2 && f.wire == 5) ev.u.pos.lon_i = (int32_t)(uint32_t)f.v;
            else if (f.field == 3 && f.wire == 0) ev.u.pos.alt = (int32_t)f.v;
            else if (f.field == 4 && f.wire == 5) ev.u.pos.time = (uint32_t)f.v;
        }
        if (in.err)
            return;
        if (ev.u.pos.has_latlon) {
            nd->has_pos = 1;
            nd->lat_i = ev.u.pos.lat_i;
            nd->lon_i = ev.u.pos.lon_i;
            nd->alt = ev.u.pos.alt;
            nd->pos_time = ev.u.pos.time;
        }
        emit(n, &ev);
        return;
    case PORT_ROUTING: {   /* ACK o NAK de un envío nuestro: Routing { error_reason = 3 } */
        if (pk->to != n->my_num || !pk->request_id)
            return;
        uint8_t error = 0, ch = pk->channel;
        while (pb_next(&in, &f))
            if (f.field == 3 && f.wire == 0)
                error = (uint8_t)f.v;
        rel_stop(n, pk->request_id, &ch);
        ack_event(n, pk->request_id, pk->from, error, 0, ch);
        return;
    }
    default:
        return;
    }
}

static void maybe_rebroadcast(nucleo_t *n, const uint8_t *raw, size_t len, uint32_t from, uint32_t id, uint8_t flags,
                              uint32_t to, uint8_t next_hop, float snr)
{
    uint8_t hop_limit = flags & 0x07;
    if (n->role == NUCLEO_ROLE_CLIENT_MUTE || hop_limit == 0 || to == n->my_num || from == n->my_num)
        return;
    if (next_hop && next_hop != (uint8_t)(n->my_num & 0xFF))   /* ruta dirigida a otro (NextHopRouter) */
        return;
    int slot = -1;
    for (int i = 0; i < NUCLEO_PENDING; i++)
        if (!n->pend[i].used) { slot = i; break; }
    if (slot < 0 || len > MP_MAX_LORA)
        return;
    uint8_t pkt[MP_MAX_LORA];
    memcpy(pkt, raw, len);
    pkt[12] = (uint8_t)((flags & ~0x07) | (hop_limit - 1));
    pkt[15] = (uint8_t)(n->my_num & 0xFF);        /* relay_node */
    /* RadioInterface::getTxDelayMsecWeighted */
    uint8_t cw = map_cw(snr, -20, 10);
    uint16_t base, rnd;
    if (n->role == NUCLEO_ROLE_ROUTER) { base = 0; rnd = (uint16_t)(2 * cw); }
    else { base = 2 * CW_MAX; rnd = (uint16_t)(1u << cw); }
    uint16_t txid = modem_tx(n, pkt, len, base, rnd);
    pend_set(n, slot, txid, from, id, 0);
}

static void handle_rx(nucleo_t *n, const uint8_t *p, size_t plen)
{
    if (plen < 12 + HDR || plen - 12 > MP_MAX_LORA)   /* un paquete LoRa no pasa de 255 B: el módem no es de fiar */
        return;
    int16_t rssi = (int16_t)mp_get16(p);
    float snr = (int16_t)mp_get16(p + 2) / 4.0f;
    const uint8_t *raw = p + 12;
    size_t len = plen - 12;
    util_add(n, nucleo_time_on_air_ms(n->sf, n->bw_hz, n->cr, PREAMBLE, len));

    uint32_t to = mp_get32(raw), from = mp_get32(raw + 4), id = mp_get32(raw + 8);
    uint8_t flags = raw[12], chash = raw[13], next_hop = raw[14], relay = raw[15];

    if (seen_check_add(n, from, id)) {
        /* ReliableRouter: oír a otro retransmitir un paquete nuestro es un ACK implícito */
        uint8_t ch;
        if (from == n->my_num && rel_stop(n, id, &ch))
            ack_event(n, id, n->my_num, NUCLEO_ACK_OK, 1, ch);
        /* duplicado: si otro ya lo ha retransmitido, no hace falta que lo hagamos (FloodingRouter) */
        for (int i = 0; i < NUCLEO_PENDING; i++)
            if (n->pend[i].used && !n->pend[i].own && n->pend[i].from == from && n->pend[i].id == id) {
                uint8_t b[2];
                mp_put16(b, n->pend[i].txid);
                send_modem(n, MP_TX_CANCEL, b, 2);
            }
        return;
    }

    nucleo_node_t *nd = node_get(n, from);
    nd->last_heard_ms = now(n);
    nd->snr = snr;

    nucleo_pkt_t pk;
    memset(&pk, 0, sizeof(pk));
    pk.from = from; pk.to = to; pk.id = id;
    pk.hop_limit = flags & 0x07;
    pk.hop_start = (uint8_t)((flags & 0xE0) >> 5);
    pk.want_ack = (flags & 0x08) != 0;
    pk.next_hop = next_hop;
    pk.relay_node = relay;
    pk.rssi = rssi;
    pk.snr = snr;
    pk.channel = 0xFF;
    nd->hops_away = (pk.hop_start && pk.hop_start >= pk.hop_limit) ? (uint8_t)(pk.hop_start - pk.hop_limit) : 0xFF;

    uint8_t dec[MP_MAX_LORA];
    size_t dlen = len - HDR;
    /* Router::perhapsDecode: canal 0 + dirigido a nosotros = candidato a clave pública */
    if (chash == 0 && to == n->my_num && dlen > NUCLEO_PKI_OVERHEAD) {
        const uint8_t *sh = node_shared(n, nd);
        if (sh && nucleo_pki_decrypt(sh, from, id, raw + HDR, dlen, dec) &&
            decode_data(dec, dlen - NUCLEO_PKI_OVERHEAD, &pk)) {
            pk.channel = 0;
            pk.pki = 1;
            nd->channel = 0;
        }
    }
    for (uint8_t c = 0; c < NUCLEO_MAX_CHANNELS && !pk.portnum; c++) {
        if (!n->ch[c].used || n->ch[c].hash != chash)
            continue;
        memcpy(dec, raw + HDR, dlen);
        nucleo_channel_crypt(&n->ch[c], from, id, dec, dlen);
        if (decode_data(dec, dlen, &pk)) {
            pk.channel = c;
            nd->channel = c;
            break;
        }
    }

    nucleo_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = NUCLEO_EV_PACKET;
    ev.pkt = pk;
    emit(n, &ev);
    if (pk.portnum)
        handle_app(n, &pk, nd);

    /* ReliableRouter::sniffReceived: confirmar lo que nos mandan con want_ack */
    if (to == n->my_num && from != n->my_num) {
        if (pk.want_ack) {
            if (!pk.portnum)   /* ReliableRouter: PKI de alguien sin clave conocida, o canal que no tenemos */
                send_routing(n, from, 0, id, chash == 0 && !nd->has_key ? NUCLEO_ERR_PKI_UNKNOWN_PUBKEY
                                                                        : NUCLEO_ERR_NO_CHANNEL,
                             response_hop_limit(n, &pk));
            else if (!pk.request_id && !pk.reply_id)
                send_routing(n, from, pk.channel, id, NUCLEO_ACK_OK, response_hop_limit(n, &pk));
            else if (nd->hops_away == 0 || next_hop)
                send_routing(n, from, pk.channel, id, NUCLEO_ACK_OK, 0);
        } else if (pk.portnum && next_hop == (uint8_t)(n->my_num & 0xFF) && pk.hop_limit > 0) {
            send_routing(n, from, pk.channel, id, NUCLEO_ACK_OK, 0);
        }
    }

    /* Meshtastic rebroadcast_mode ALL: se retransmite aunque no sea de nuestros canales */
    maybe_rebroadcast(n, raw, len, from, id, flags, to, next_hop, snr);
}

/* Cifra y manda un Data ya codificado. hop_limit es el que se usa tal cual (0 = sólo vecinos). */
static uint32_t send_encoded_(nucleo_t *n, uint32_t to, uint8_t chidx, const uint8_t *data, size_t dlen, uint32_t id,
                              uint8_t want_ack, uint8_t hop_limit, uint8_t *err);

/* Avisa al host de cada envío propio de datos (no de los ACK/NAK que genera el núcleo). */
static uint32_t send_encoded(nucleo_t *n, uint32_t to, uint8_t chidx, const uint8_t *data, size_t dlen, uint32_t id,
                             uint8_t want_ack, uint8_t hop_limit, uint8_t *err)
{
    uint8_t e = 0;
    uint32_t r = send_encoded_(n, to, chidx, data, dlen, id, want_ack, hop_limit, &e);
    if (err)
        *err = e;
    uint16_t port = data_port(data, dlen);
    if (port != PORT_ROUTING) {
        nucleo_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = NUCLEO_EV_SENT;
        ev.pkt.from = n->my_num;
        ev.pkt.to = to;
        ev.pkt.id = r ? r : id;
        ev.pkt.channel = chidx;
        ev.pkt.want_ack = want_ack;
        ev.pkt.hop_limit = ev.pkt.hop_start = hop_limit;
        ev.pkt.portnum = port;
        ev.pkt.pki = r && wants_pki(n, to, port);
        ev.pkt.data = data;
        ev.pkt.data_len = (uint8_t)(dlen < 255 ? dlen : 255);
        ev.u.sent.err = r ? 0 : (e ? e : NUCLEO_ERR_NO_INTERFACE);
        emit(n, &ev);
    }
    return r;
}

static uint32_t send_encoded_(nucleo_t *n, uint32_t to, uint8_t chidx, const uint8_t *data, size_t dlen, uint32_t id,
                              uint8_t want_ack, uint8_t hop_limit, uint8_t *err)
{
    uint8_t dummy;
    if (!err)
        err = &dummy;
    if (!n->configured) { *err = NUCLEO_ERR_NO_INTERFACE; return 0; }
    if (chidx >= NUCLEO_MAX_CHANNELS || !n->ch[chidx].used) { *err = NUCLEO_ERR_NO_CHANNEL; return 0; }
    const uint8_t *sh = 0;
    if (wants_pki(n, to, data_port(data, dlen))) {
        /* Router::perhapsEncode: sin la clave del destino no se manda (Meshtastic rechaza los directos "legacy") */
        sh = node_shared(n, node_find(n, to));
        if (!sh) { *err = NUCLEO_ERR_PKI_SEND_FAIL_PUBLIC_KEY; return 0; }
        if (dlen == 0 || HDR + dlen + NUCLEO_PKI_OVERHEAD > MP_MAX_LORA) { *err = NUCLEO_ERR_TOO_LARGE; return 0; }
    }
    if (dlen == 0 || HDR + dlen > MP_MAX_LORA) { *err = NUCLEO_ERR_TOO_LARGE; return 0; }
    int rslot = -1;
    if (want_ack) {
        for (int i = 0; i < NUCLEO_RELIABLE; i++)
            if (!n->rel[i].used) { rslot = i; break; }
        if (rslot < 0) { *err = NUCLEO_ERR_NO_INTERFACE; return 0; }
    }
    uint8_t pkt[MP_MAX_LORA];
    if (!sh)
        memcpy(pkt + HDR, data, dlen);
    if (!id) {
        id = n->next_pkt_id++;
        if (!id)
            id = n->next_pkt_id++;
    }
    if (hop_limit > 7)
        hop_limit = 7;
    uint8_t flags = (uint8_t)((hop_limit & 0x07) | (want_ack ? 0x08 : 0) | ((hop_limit << 5) & 0xE0));
    put_header(pkt, to, n->my_num, id, flags, sh ? 0 : n->ch[chidx].hash, 0, (uint8_t)(n->my_num & 0xFF));
    if (sh) {
        nucleo_pki_encrypt(sh, n->my_num, id, n->io.random32(n->io.user), data, dlen, pkt + HDR);
        dlen += NUCLEO_PKI_OVERHEAD;
    } else {
        nucleo_channel_crypt(&n->ch[chidx], n->my_num, id, pkt + HDR, dlen);
    }
    seen_check_add(n, n->my_num, id);
    /* RadioInterface::getTxDelayMsec: ventana según la ocupación del canal */
    uint16_t txid = modem_tx(n, pkt, HDR + dlen, 0, (uint16_t)(1u << map_cw(nucleo_channel_util(n), 0, 100)));
    for (int i = 0; i < NUCLEO_PENDING; i++)
        if (!n->pend[i].used) {
            pend_set(n, i, txid, n->my_num, id, 1);
            break;
        }
    if (rslot >= 0) {
        n->rel[rslot].used = 1;
        n->rel[rslot].id = id;
        n->rel[rslot].to = to;
        n->rel[rslot].ch = chidx;
        n->rel[rslot].txid = txid;
        n->rel[rslot].waiting = 1;
        n->rel[rslot].next_ms = now(n) + 60000;   /* se fija de verdad cuando el módem dice que ha salido */
        n->rel[rslot].tries = (uint8_t)((to == NUCLEO_BROADCAST ? RELIABLE_RETX_BCAST : RELIABLE_RETX_UNICAST) - 1);
        n->rel[rslot].len = (uint8_t)(HDR + dlen);
        memcpy(n->rel[rslot].pkt, pkt, HDR + dlen);
    }
    return id;
}

static uint32_t send_data(nucleo_t *n, uint32_t to, uint8_t chidx, uint16_t port, const uint8_t *pl, size_t pll,
                          uint8_t want_response, uint8_t want_ack)
{
    uint8_t d[MP_MAX_LORA];
    pb_out_t o = {d, d + sizeof(d) - HDR, 0};
    pb_varint(&o, 1, port);
    pb_bytes(&o, 2, pl, pll);
    if (want_response)
        pb_varint(&o, 3, 1);
    if (o.err)
        return 0;
    return send_encoded(n, to, chidx, d, (size_t)(o.p - d), 0, want_ack, n->hop_limit, 0);
}

uint32_t nucleo_send_data(nucleo_t *n, uint32_t to, uint8_t channel, const uint8_t *data, size_t len, uint32_t id,
                          uint8_t want_ack, uint8_t hop_limit, uint8_t *err)
{
    return send_encoded(n, to, channel, data, len, id, want_ack, hop_limit ? hop_limit : n->hop_limit, err);
}

/* ------------------------------------------------------------------ API */
void nucleo_init(nucleo_t *n, const nucleo_io_t *io)
{
    memset(n, 0, sizeof(*n));
    n->io = *io;
    mp_reader_init(&n->rd);
    n->region = NUCLEO_EU_868;
    n->preset = NUCLEO_LONG_FAST;
    n->role = NUCLEO_ROLE_CLIENT;
    n->hop_limit = 3;
    n->power_dbm = 20;
    strcpy(n->long_name, "Nodo");
    uint8_t one = 1;
    nucleo_set_channel(n, 0, "", &one, 1);
    n->next_pkt_id = n->io.random32(n->io.user);
    n->hello_ms = now(n) - HELLO_RETRY_MS;
}

void nucleo_set_private_key(nucleo_t *n, const uint8_t priv[32])
{
    memcpy(n->priv_key, priv, 32);
    nucleo_pki_keypair(n->priv_key, n->pub_key);
    n->has_keys = 1;
    for (int i = 0; i < NUCLEO_MAX_NODES; i++)
        n->nodes[i].has_shared = 0;
}

int nucleo_forget_node(nucleo_t *n, uint32_t num)
{
    nucleo_node_t *nd = node_find(n, num);
    if (!nd)
        return -1;
    memset(nd, 0, sizeof(*nd));
    return 0;
}

int nucleo_disable_channel(nucleo_t *n, uint8_t idx)
{
    if (idx == 0 || idx >= NUCLEO_MAX_CHANNELS)
        return -1;
    memset(&n->ch[idx], 0, sizeof(n->ch[idx]));
    return 0;
}

void nucleo_set_radio(nucleo_t *n, nucleo_region_t region, nucleo_preset_t preset, int8_t power_dbm)
{
    n->region = region;
    n->preset = preset;
    n->power_dbm = power_dbm;
    for (uint8_t i = 0; i < NUCLEO_MAX_CHANNELS; i++)
        if (n->ch[i].used)
            chan_rehash(n, i);   /* el canal sin nombre se llama como el preset */
    if (n->modem_ok)
        modem_configure(n);
}

void nucleo_set_role(nucleo_t *n, nucleo_role_t role, uint8_t hop_limit)
{
    n->role = role;
    n->hop_limit = hop_limit > 7 ? 7 : hop_limit;
}

void nucleo_set_owner(nucleo_t *n, const char *long_name, const char *short_name)
{
    snprintf(n->long_name, sizeof(n->long_name), "%s", long_name);
    snprintf(n->short_name, sizeof(n->short_name), "%s", short_name);
}

int nucleo_set_channel(nucleo_t *n, uint8_t idx, const char *name, const uint8_t *psk, size_t psk_len)
{
    if (idx >= NUCLEO_MAX_CHANNELS || strlen(name) >= sizeof(n->ch[0].name))
        return -1;
    if (psk_len > 16 && psk_len != 32)   /* antes de tocar nada: un canal mal puesto deja de funcionar */
        return -1;
    nucleo_channel_t *c = &n->ch[idx];
    memset(c, 0, sizeof(*c));
    strcpy(c->name, name);
    if (psk_len <= sizeof(c->psk)) {
        memcpy(c->psk, psk, psk_len);
        c->psk_len = (uint8_t)psk_len;
    }
    if (psk_len == 1) {           /* Channels::getKey: clave corta */
        if (psk[0]) {
            memcpy(c->key, DEFAULT_PSK, 16);
            c->key[15] = (uint8_t)(c->key[15] + psk[0] - 1);
            c->keylen = 16;
        }
    } else if (psk_len == 0) {
        c->keylen = 0;
    } else if (psk_len <= 16) {   /* clave incompleta: se rellena con ceros, como Meshtastic */
        memcpy(c->key, psk, psk_len);
        c->keylen = 16;
    } else if (psk_len == 32) {
        memcpy(c->key, psk, 32);
        c->keylen = 32;
    } else {
        return -1;
    }
    c->used = 1;
    c->pos_precision = psk_len <= 1 ? 13 : 32;   /* clave pública (o ninguna): posición aproximada, como Meshtastic */
    chan_rehash(n, idx);
    if (idx == 0 && n->modem_ok)
        modem_configure(n);       /* el nombre del canal 0 decide la frecuencia */
    return 0;
}

static void owner_id(const nucleo_t *n, char out[12]) { snprintf(out, 12, "!%08x", (unsigned)n->my_num); }

uint32_t nucleo_send_text(nucleo_t *n, uint32_t to, uint8_t channel, const char *text, uint8_t want_ack)
{
    size_t l = strlen(text);
    if (l == 0 || l > 200)
        return 0;
    return send_data(n, to, channel, PORT_TEXT, (const uint8_t *)text, l, 0, want_ack);
}

uint32_t nucleo_send_toque(nucleo_t *n, uint32_t to, uint8_t channel, const uint8_t *payload, size_t len,
                           uint32_t reply_id, uint8_t want_ack)
{
    uint8_t d[64];
    pb_out_t o = {d, d + sizeof(d), 0};
    pb_varint(&o, 1, 256);   /* PRIVATE_APP */
    pb_bytes(&o, 2, payload, len);
    if (reply_id)
        pb_fixed32(&o, 7, reply_id);   /* Data.reply_id */
    if (o.err || !len)
        return 0;
    return send_encoded(n, to, channel, d, (size_t)(o.p - d), 0, want_ack, n->hop_limit, 0);
}

uint32_t nucleo_send_nodeinfo(nucleo_t *n, uint32_t to, uint8_t want_response)
{
    uint8_t u[140];
    char id[12];
    owner_id(n, id);
    pb_out_t o = {u, u + sizeof(u), 0};
    pb_string(&o, 1, id);
    pb_string(&o, 2, n->long_name);
    if (n->short_name[0])
        pb_string(&o, 3, n->short_name);
    /* HardwareModel: HELTEC_V2_0 = 5, HELTEC_V2_1 = 10 */
    pb_varint(&o, 5, n->board == MP_BOARD_HELTEC_V2_0 ? 5 : n->board == MP_BOARD_HELTEC_V2_1 ? 10 : 255);
    if (n->has_keys)
        pb_bytes(&o, 8, n->pub_key, 32);
    if (o.err)
        return 0;
    n->nodeinfo_ms = now(n);
    return send_data(n, to, 0, PORT_NODEINFO, u, (size_t)(o.p - u), want_response, 0);
}

static uint32_t send_position_prec(nucleo_t *n, uint8_t channel, int32_t lat_i, int32_t lon_i, int32_t alt,
                                   uint32_t time, uint8_t prec)
{
    uint8_t b[40];
    pb_out_t o = {b, b + sizeof(b), 0};
    if (prec > 0 && prec < 32) {   /* PositionModule::allocPositionPacket: se borran los bits bajos y se centra */
        uint32_t mask = UINT32_MAX << (32 - prec);
        lat_i = (int32_t)(((uint32_t)lat_i & mask) + (1u << (31 - prec)));
        lon_i = (int32_t)(((uint32_t)lon_i & mask) + (1u << (31 - prec)));
    }
    pb_fixed32(&o, 1, (uint32_t)lat_i);
    pb_fixed32(&o, 2, (uint32_t)lon_i);
    if (alt && prec >= 32)   /* con la posición aproximada tampoco se da la altitud exacta */
        pb_varint(&o, 3, (uint64_t)(int64_t)alt);
    if (time)
        pb_fixed32(&o, 4, time);
    if (prec)
        pb_varint(&o, 23, prec);   /* precision_bits */
    return send_data(n, NUCLEO_BROADCAST, channel, PORT_POSITION, b, (size_t)(o.p - b), 0, 0);
}

uint32_t nucleo_send_position(nucleo_t *n, uint8_t channel, int32_t lat_i, int32_t lon_i, int32_t alt, uint32_t time)
{
    return send_position_prec(n, channel, lat_i, lon_i, alt, time, 32);
}

int nucleo_set_position(nucleo_t *n, int32_t lat_i, int32_t lon_i, int32_t alt, uint32_t time, uint8_t fixed)
{
    if (!lat_i && !lon_i)
        return -1;   /* 0,0: sin posición */
    if (!fixed && n->pos.fixed)
        return -1;   /* hay una fija: manda sobre el GPS del host */
    uint8_t nuevo = !n->pos.has || n->pos.fixed != fixed;
    n->pos.lat_i = lat_i;
    n->pos.lon_i = lon_i;
    n->pos.alt = alt;
    n->pos.time = time;
    n->pos.has = 1;
    n->pos.fixed = fixed;
    if (nuevo || fixed)
        n->pos_sent = 0;   /* primera posición, cambio de origen o fija nueva: se reparte ya */
    return 0;
}

void nucleo_clear_fixed_position(nucleo_t *n)
{
    if (n->pos.fixed)
        memset(&n->pos, 0, sizeof(n->pos));   /* hasta que el host vuelva a mandar su GPS */
}

void nucleo_set_position_interval(nucleo_t *n, uint32_t secs, uint8_t smart)
{
    n->pos_interval_s = secs;
    n->pos_smart = smart;
}

int nucleo_set_channel_precision(nucleo_t *n, uint8_t idx, uint8_t bits)
{
    if (idx >= NUCLEO_MAX_CHANNELS || !n->ch[idx].used || bits > 32)
        return -1;
    n->ch[idx].pos_precision = bits;
    return 0;
}

/* PositionModule::runOnce: reparte la posición propia cuando toca */
#define POS_DEFAULT_S 900
#define POS_SMART_MIN_MS 30000
#define POS_SMART_M 100
static void position_tick(nucleo_t *n, uint32_t t)
{
    if (!n->configured || !n->pos.has)
        return;
    uint32_t every = (n->pos_interval_s ? n->pos_interval_s : POS_DEFAULT_S) * 1000u;
    int toca = !n->pos_sent || t - n->pos_sent_ms >= every;
    if (!toca && n->pos_smart && t - n->pos_sent_ms >= POS_SMART_MIN_MS) {
        /* distancia aproximada sin trigonometría: 1e-7 grados = 1,11 cm; la longitud por cos(40°) ~ 0,77 */
        int64_t dlat = (int64_t)n->pos.lat_i - n->pos_sent_lat, dlon = (int64_t)n->pos.lon_i - n->pos_sent_lon;
        double my = dlat * 0.0111, mx = dlon * 0.0111 * 0.77;
        toca = mx * mx + my * my >= (double)POS_SMART_M * POS_SMART_M;
    }
    if (!toca)
        return;
    for (uint8_t i = 0; i < NUCLEO_MAX_CHANNELS; i++) {
        if (!n->ch[i].used || !n->ch[i].pos_precision)
            continue;
        if (send_position_prec(n, i, n->pos.lat_i, n->pos.lon_i, n->pos.alt, n->pos.time, n->ch[i].pos_precision))
            logf_(n, "posición propia%s repartida por el canal %u (%u bits)", n->pos.fixed ? " fija" : "", i,
                  n->ch[i].pos_precision);
        break;
    }
    /* aunque no haya canal para ella, se marca: no se reintenta cada 100 ms */
    n->pos_sent = 1;
    n->pos_sent_ms = t;
    n->pos_sent_lat = n->pos.lat_i;
    n->pos_sent_lon = n->pos.lon_i;
}

void nucleo_request_status(nucleo_t *n) { send_modem(n, MP_STATUS_REQ, 0, 0); }

static void modem_lost(nucleo_t *n, const char *why)
{
    logf_(n, "módem perdido (%s): se vuelve a saludar", why);
    n->modem_ok = 0;
    n->configured = 0;
    for (int i = 0; i < NUCLEO_PENDING; i++)
        n->pend[i].used = 0;
}

static void handle_frame(nucleo_t *n, uint8_t type, const uint8_t *p, size_t len)
{
    nucleo_event_t ev;
    memset(&ev, 0, sizeof(ev));
    n->last_frame_ms = now(n);
    switch (type) {
    case MP_INFO:
        if (len < 12)
            return;
        n->board = p[1];
        n->chip = p[2];
        memcpy(n->mac, p + 3, 6);
        /* NodeDB::pickNewNodeNum: número provisional a partir de la MAC
         * (con claves PKI, Meshtastic 2.8 usa el CRC32 de la clave pública: pendiente) */
        n->my_num = ((uint32_t)n->mac[2] << 24) | ((uint32_t)n->mac[3] << 16) | ((uint32_t)n->mac[4] << 8) | n->mac[5];
        if (!n->short_name[0])
            snprintf(n->short_name, sizeof(n->short_name), "%04x", (unsigned)(n->my_num & 0xFFFF));
        n->modem_ok = 1;
        modem_configure(n);
        return;
    case MP_CONFIG_ACK:
        if (len < 10)
            return;
        if (p[0] != MP_OK) {
            ev.type = NUCLEO_EV_MODEM_ERROR;
            ev.u.text = p[0] == MP_ERR_BAND ? "frecuencia fuera de las sub-bandas permitidas" : "parámetros de radio no válidos";
            emit(n, &ev);
            return;
        }
        n->configured = 1;
        n->slot_ms = mp_get16(p + 2);
        ev.type = NUCLEO_EV_READY;
        ev.u.ready.my_num = n->my_num;
        ev.u.ready.board = n->board;
        ev.u.ready.chip = n->chip;
        ev.u.ready.power = (int8_t)p[1];
        ev.u.ready.slot_ms = n->slot_ms;
        ev.u.ready.freq_hz = n->freq_hz;
        emit(n, &ev);
        nucleo_send_nodeinfo(n, NUCLEO_BROADCAST, 0);
        return;
    case MP_RX:
        handle_rx(n, p, len);
        return;
    case MP_TX_RESULT: {
        if (len < 5)
            return;
        uint16_t txid = mp_get16(p);
        if (p[2] == MP_TX_NOT_CONFIGURED) {   /* el módem se ha reiniciado y ha perdido la configuración */
            modem_lost(n, "sin configurar");
            return;
        }
        for (int i = 0; i < NUCLEO_RELIABLE; i++)
            if (n->rel[i].used && n->rel[i].waiting && n->rel[i].txid == txid) {
                n->rel[i].waiting = 0;
                if (p[2] == MP_TX_DUTY) {   /* no se va a poder: se avisa ya, como Meshtastic */
                    n->rel[i].used = 0;
                    ack_event(n, n->rel[i].id, n->my_num, NUCLEO_ERR_DUTY_CYCLE, 1, n->rel[i].ch);
                } else {
                    n->rel[i].next_ms = now(n) + retx_ms(n, n->rel[i].len);
                }
            }
        for (int i = 0; i < NUCLEO_PENDING; i++)
            if (n->pend[i].used && n->pend[i].txid == txid) {
                n->pend[i].used = 0;
                if (p[2] == MP_TX_SENT)
                    util_add(n, mp_get16(p + 3));
                if (n->pend[i].own) {
                    ev.type = NUCLEO_EV_TX_RESULT;
                    ev.u.tx.id = n->pend[i].id;
                    ev.u.tx.status = p[2];
                    ev.u.tx.toa_ms = mp_get16(p + 3);
                    emit(n, &ev);
                }
            }
        return;
    }
    case MP_STATUS:
        if (len < MP_STATUS_LEN)
            return;
        ev.type = NUCLEO_EV_STATUS;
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

void nucleo_feed(nucleo_t *n, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        uint8_t type, seq;
        const uint8_t *p;
        size_t l;
        if (mp_reader_push(&n->rd, buf[i], &type, &seq, &p, &l))
            handle_frame(n, type, p, l);
    }
}

void nucleo_tick(nucleo_t *n)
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
        nucleo_request_status(n);
    }
    if (n->configured && t - n->nodeinfo_ms >= NODEINFO_EVERY_MS)
        nucleo_send_nodeinfo(n, NUCLEO_BROADCAST, 0);
    position_tick(n, t);
    /* NextHopRouter::doRetransmissions */
    for (int i = 0; n->configured && i < NUCLEO_RELIABLE; i++) {
        if (!n->rel[i].used || (int32_t)(t - n->rel[i].next_ms) < 0)
            continue;
        if (!n->rel[i].tries) {
            n->rel[i].used = 0;
            ack_event(n, n->rel[i].id, n->my_num, NUCLEO_ERR_MAX_RETRANSMIT, 1, n->rel[i].ch);
            continue;
        }
        n->rel[i].tries--;
        n->rel[i].txid = modem_tx(n, n->rel[i].pkt, n->rel[i].len, 0,
                                  (uint16_t)(1u << map_cw(nucleo_channel_util(n), 0, 100)));
        n->rel[i].waiting = 1;
        n->rel[i].next_ms = t + 60000;
        logf_(n, "reintento del paquete %08x (quedan %u)", (unsigned)n->rel[i].id, n->rel[i].tries);
    }
}
