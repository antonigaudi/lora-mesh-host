/* API de cliente de Meshtastic sobre el núcleo MeshCore. Ver api_mc_mt.h. GPL-3.0-or-later.
 * Misma forma que nucleo/src/api_mt.c (que no se toca): PhoneAPI de Meshtastic 2.8.4. */
#include "api_mc_mt.h"
#include "pb.h"
#include <stdio.h>
#include <string.h>

enum { TR_PACKET = 1, TR_WANT_CONFIG = 3, TR_DISCONNECT = 4, TR_HEARTBEAT = 7 };
enum {
    FR_ID = 1, FR_PACKET = 2, FR_MY_INFO = 3, FR_NODE_INFO = 4, FR_CONFIG = 5, FR_CONFIG_COMPLETE = 7,
    FR_MODULE_CONFIG = 9, FR_CHANNEL = 10, FR_QUEUE_STATUS = 11, FR_METADATA = 13
};
enum { PORT_TEXT = 1, PORT_POSITION = 3, PORT_NODEINFO = 4, PORT_ROUTING = 5, PORT_ADMIN = 6, PORT_WAYPOINT = 8,
       PORT_PRIVATE = 256 };
enum { AD_GET_CHANNEL_REQ = 1, AD_GET_CHANNEL_RESP = 2, AD_GET_OWNER_REQ = 3, AD_GET_OWNER_RESP = 4,
       AD_GET_CONFIG_REQ = 5, AD_GET_CONFIG_RESP = 6, AD_GET_MODULE_REQ = 7, AD_GET_MODULE_RESP = 8,
       AD_GET_METADATA_REQ = 12, AD_GET_METADATA_RESP = 13, AD_SET_OWNER = 32, AD_SET_CHANNEL = 33,
       AD_REMOVE_NODE = 38, AD_SESSION_PASSKEY = 101 };
#define NONCE_ONLY_CONFIG 69420
#define NONCE_ONLY_NODES 69421
#define DEVICESTATE_VERSION 25
#define MIN_APP_VERSION 30200
#define HW_PRIVATE 255
#define BCAST 0xFFFFFFFFu
#define ERR_BAD_REQUEST 32
#define ROLE_ROUTER 2

static void put_float(pb_out_t *o, uint32_t field, float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    pb_fixed32(o, field, u);
}
static void put_sub(pb_out_t *o, uint32_t field, const uint8_t *b, const pb_out_t *inner)
{
    static const uint8_t vacio[1] = {0};
    size_t l = (size_t)(inner->p - b);
    pb_bytes(o, field, l ? b : vacio, l);
    if (inner->err)
        o->err = 1;
}
static uint32_t unix_now(mcmt_t *a) { return a->unix_time ? a->unix_time(a->user) : 0; }
static uint32_t my_num(const mcmt_t *a) { return mc_short_id(a->n->pub); }
static uint32_t rnd(mcmt_t *a) { return a->n->io.random32(a->n->io.user); }

static void fr_send(mcmt_t *a, uint32_t field, const uint8_t *inner, size_t len)
{
    uint8_t b[MCMT_MAX];
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_varint(&o, FR_ID, ++a->fr_id);
    static const uint8_t vacio[1] = {0};
    pb_bytes(&o, field, len ? inner : vacio, len);
    if (!o.err)
        a->send(a->user, b, (size_t)(o.p - b));
}

static void short_name(const char *name, char out[5])
{
    size_t i = 0, o = 0;
    while (name[i] && o < 4) {
        uint8_t c = (uint8_t)name[i];
        size_t l = (c & 0x80) == 0 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 4;
        if (o + l > 4)
            break;
        memcpy(out + o, name + i, l);
        o += l;
        i += l;
    }
    out[o] = 0;
}

/* ------------------------------------------------------------------ "nodos de nombre" (remitentes de canal) */
uint32_t mcmt_sender_num(const mc_t *n, const char *text, const char **body, char *name, size_t cap)
{
    const char *sep = strstr(text, ": ");
    *body = text;
    name[0] = 0;
    if (!sep || (size_t)(sep - text) >= cap || sep == text)
        return 0;
    memcpy(name, text, (size_t)(sep - text));
    name[sep - text] = 0;
    *body = sep + 2;
    int found = -1;
    for (int i = 0; i < MC_MAX_CONTACTS; i++) {
        const mc_contact_t *c = mc_contact(n, i);
        if (c && !strcmp(c->name, name)) {
            if (found >= 0) { found = -2; break; }
            found = i;
        }
    }
    if (found >= 0)
        return mc_short_id(n->contacts[found].pub);
    uint32_t h = 5381;
    for (const char *s = name; *s; s++)
        h = h * 33 + (uint8_t)*s;
    return 0x4D000000u | (h & 0xFFFFFF);   /* 'M'....... */
}

size_t mcmt_data_wrap(uint32_t from, const uint8_t *payload, size_t len, uint8_t *out)
{
    out[0] = (uint8_t)(from >> 24);
    out[1] = (uint8_t)(from >> 16);
    out[2] = (uint8_t)(from >> 8);
    out[3] = (uint8_t)from;
    memcpy(out + MCMT_DATA_HDR, payload, len);
    return len + MCMT_DATA_HDR;
}

uint32_t mcmt_data_unwrap(const uint8_t *in, size_t in_len, const uint8_t **payload, size_t *len)
{
    if (in_len <= MCMT_DATA_HDR)
        return 0;
    *payload = in + MCMT_DATA_HDR;
    *len = in_len - MCMT_DATA_HDR;
    return ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) | ((uint32_t)in[2] << 8) | in[3];
}

/* ------------------------------------------------------------------ paquetes hacia la app */
typedef struct {
    uint32_t from, to, id, rx_time;
    uint8_t channel, hop_start, pki, has_rx;
    int16_t rssi;
    float snr;
    const uint8_t *public_key;
    const uint8_t *data;
    size_t data_len;
} pkt_app_t;

static void send_packet(mcmt_t *a, const pkt_app_t *p)
{
    uint8_t b[MCMT_MAX - 16];
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_fixed32(&o, 1, p->from);
    pb_fixed32(&o, 2, p->to);
    if (p->channel)
        pb_varint(&o, 3, p->channel);
    pb_bytes(&o, 4, p->data, p->data_len);
    pb_fixed32(&o, 6, p->id);
    if (p->rx_time)
        pb_fixed32(&o, 7, p->rx_time);
    if (p->has_rx) {
        put_float(&o, 8, p->snr);
        pb_varint(&o, 12, (uint64_t)(int64_t)p->rssi);
    }
    if (p->hop_start)
        pb_varint(&o, 15, p->hop_start);   /* hop_limit 0: los saltos que ha dado = hop_start */
    if (p->public_key)
        pb_bytes(&o, 16, p->public_key, 32);
    if (p->pki)
        pb_varint(&o, 17, 1);
    if (!o.err)
        fr_send(a, FR_PACKET, b, (size_t)(o.p - b));
}

/* Data { portnum = 1, payload = 2, request_id = 6 } */
static size_t data_pb(uint8_t *b, size_t cap, uint32_t port, const void *payload, size_t len, uint32_t request_id)
{
    pb_out_t o = {b, b + cap, 0};
    pb_varint(&o, 1, port);
    pb_bytes(&o, 2, payload, len);
    if (request_id)
        pb_fixed32(&o, 6, request_id);
    return o.err ? 0 : (size_t)(o.p - b);
}

static void send_routing(mcmt_t *a, uint32_t from, uint32_t request_id, uint8_t error, uint8_t ch)
{
    uint8_t routing[2] = {0x18, error}, d[24];
    pkt_app_t p;
    memset(&p, 0, sizeof(p));
    p.from = from;
    p.to = my_num(a);
    p.id = rnd(a);
    p.rx_time = unix_now(a);
    p.channel = ch;
    p.data = d;
    p.data_len = data_pb(d, sizeof(d), PORT_ROUTING, routing, 2, request_id);
    send_packet(a, &p);
}

static void send_queue_status(mcmt_t *a, int32_t res, uint32_t id)
{
    uint8_t b[24];
    pb_out_t o = {b, b + sizeof(b), 0};
    if (res)
        pb_varint(&o, 1, (uint64_t)(int64_t)res);
    pb_varint(&o, 2, (uint64_t)mc_tx_free(a->n));
    pb_varint(&o, 3, MC_RELIABLE);
    if (id)
        pb_varint(&o, 4, id);
    fr_send(a, FR_QUEUE_STATUS, b, (size_t)(o.p - b));
}

/* ------------------------------------------------------------------ configuración inicial */
static void user_pb(pb_out_t *o, uint32_t num, const char *ln, int role, const uint8_t *pubkey)
{
    char id[12], sn[5];
    snprintf(id, sizeof(id), "!%08x", (unsigned)num);
    short_name(ln, sn);
    pb_string(o, 1, id);
    pb_string(o, 2, ln);
    pb_string(o, 3, sn);
    pb_varint(o, 5, HW_PRIVATE);
    if (role > 0)
        pb_varint(o, 7, (uint64_t)role);
    if (pubkey)
        pb_bytes(o, 8, pubkey, 32);
}

static void send_my_info(mcmt_t *a)
{
    uint8_t b[96];
    pb_out_t o = {b, b + sizeof(b), 0};
    int cnt = 1;
    for (int i = 0; i < MC_MAX_CONTACTS; i++)
        cnt += a->n->contacts[i].used;
    pb_varint(&o, 1, my_num(a));
    pb_varint(&o, 11, MIN_APP_VERSION);
    pb_bytes(&o, 12, a->n->pub, 16);   /* device_id */
    pb_string(&o, 13, MCMT_PIO_ENV);
    pb_varint(&o, 15, (uint64_t)cnt);
    fr_send(a, FR_MY_INFO, b, (size_t)(o.p - b));
}

static void position_pb(pb_out_t *o, uint32_t field, int32_t lat_e6, int32_t lon_e6, uint32_t t)
{
    uint8_t ps[32];
    pb_out_t op = {ps, ps + sizeof(ps), 0};
    if (lat_e6 || lon_e6) {
        pb_fixed32(&op, 1, (uint32_t)(lat_e6 * 10));   /* MeshCore: 1e-6 grados; Meshtastic: 1e-7 */
        pb_fixed32(&op, 2, (uint32_t)(lon_e6 * 10));
        if (t)
            pb_fixed32(&op, 4, t);
    }
    put_sub(o, field, ps, &op);
}

static void send_own_nodeinfo(mcmt_t *a)
{
    mc_t *n = a->n;
    uint8_t u[128], b[256];
    pb_out_t ou = {u, u + sizeof(u), 0};
    user_pb(&ou, my_num(a), n->name, n->role == MC_ROLE_REPEATER ? ROLE_ROUTER : 0, n->pub);
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_varint(&o, 1, my_num(a));
    put_sub(&o, 2, u, &ou);
    position_pb(&o, 3, n->has_pos ? n->lat : 0, n->has_pos ? n->lon : 0, 0);
    if (unix_now(a))
        pb_fixed32(&o, 5, unix_now(a));
    fr_send(a, FR_NODE_INFO, b, (size_t)(o.p - b));
}

static void send_contact(mcmt_t *a, const mc_contact_t *c)
{
    uint8_t u[128], b[256];
    pb_out_t o = {b, b + sizeof(b), 0};
    uint32_t num = mc_short_id(c->pub);
    pb_varint(&o, 1, num);
    pb_out_t ou = {u, u + sizeof(u), 0};
    user_pb(&ou, num, c->name, c->type == MC_ADV_REPEATER || c->type == MC_ADV_ROOM ? ROLE_ROUTER : 0, c->pub);
    put_sub(&o, 2, u, &ou);
    if (c->lat || c->lon)
        position_pb(&o, 3, c->lat, c->lon, c->last_advert);
    put_float(&o, 4, c->snr);
    uint32_t t = unix_now(a), heard = c->last_advert;
    if (t && c->heard_ms) {
        uint32_t hace = (a->n->io.now_ms(a->n->io.user) - c->heard_ms) / 1000;
        heard = t > hace ? t - hace : 0;
    }
    if (heard)
        pb_fixed32(&o, 5, heard);
    if (c->hops != 0xFF)
        pb_varint(&o, 9, c->hops);
    fr_send(a, FR_NODE_INFO, b, (size_t)(o.p - b));
}

/* "Nodo de nombre": remitente de un mensaje de canal que no es un contacto */
static void send_name_node(mcmt_t *a, uint32_t num, const char *name)
{
    uint8_t u[128], b[192];
    pb_out_t ou = {u, u + sizeof(u), 0};
    user_pb(&ou, num, name, 0, 0);
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_varint(&o, 1, num);
    put_sub(&o, 2, u, &ou);
    if (unix_now(a))
        pb_fixed32(&o, 5, unix_now(a));
    fr_send(a, FR_NODE_INFO, b, (size_t)(o.p - b));
}

static size_t metadata_pb(const mcmt_t *a, uint8_t *b, size_t cap)
{
    pb_out_t o = {b, b + cap, 0};
    pb_string(&o, 1, MCMT_FW_VERSION);
    pb_varint(&o, 2, DEVICESTATE_VERSION);
    if (a->n->role == MC_ROLE_REPEATER)
        pb_varint(&o, 7, ROLE_ROUTER);
    pb_varint(&o, 9, HW_PRIVATE);
    pb_varint(&o, 11, 1);   /* hasPKC: los directos van cifrados de extremo a extremo */
    return o.err ? 0 : (size_t)(o.p - b);
}

/* Channel { index = 1, settings = 2 { psk = 2, name = 3 }, role = 3 }. La "psk" es la clave del canal de MeshCore. */
static size_t channel_pb(const mcmt_t *a, uint8_t i, uint8_t *b, size_t cap)
{
    const mc_channel_t *c = i < MC_MAX_CHANNELS ? &a->n->ch[i] : 0;
    uint8_t s[96];
    pb_out_t os = {s, s + sizeof(s), 0};
    int used = c && c->keylen;
    if (used) {
        pb_bytes(&os, 2, c->secret, c->keylen);
        pb_string(&os, 3, c->name);
    }
    pb_out_t o = {b, b + cap, 0};
    if (i)
        pb_varint(&o, 1, i);
    put_sub(&o, 2, s, &os);
    uint8_t role = !used ? 0 : i == 0 ? 1 : 2;
    if (role)
        pb_varint(&o, 3, role);
    return o.err ? 0 : (size_t)(o.p - b);
}

static size_t config_inner(const mcmt_t *a, uint32_t variant, uint8_t *b, size_t cap)
{
    const mc_t *n = a->n;
    pb_out_t o = {b, b + cap, 0};
    switch (variant) {
    case 1:   /* DeviceConfig { role = 1 } */
        if (n->role == MC_ROLE_REPEATER)
            pb_varint(&o, 1, ROLE_ROUTER);
        break;
    case 6:   /* LoRaConfig a medida: bandwidth 3, spread_factor 4, coding_rate 5, region 7, override_frequency 14 */
        pb_varint(&o, 3, n->bw_hz / 1000);
        pb_varint(&o, 4, n->sf);
        pb_varint(&o, 5, n->cr);
        pb_varint(&o, 7, 3);   /* EU_868 */
        pb_varint(&o, 8, 1);
        pb_varint(&o, 9, 1);
        pb_varint(&o, 10, (uint64_t)(int64_t)n->power_dbm);
        put_float(&o, 14, n->freq_hz / 1e6f);
        break;
    case 8:   /* SecurityConfig { public_key = 1 } */
        pb_bytes(&o, 1, n->pub, 32);
        break;
    default:
        break;
    }
    return o.err ? 0 : (size_t)(o.p - b);
}

static size_t config_pb(const uint8_t *inner, size_t len, uint32_t variant, uint8_t *b, size_t cap)
{
    pb_out_t o = {b, b + cap, 0};
    static const uint8_t vacio[1] = {0};
    pb_bytes(&o, variant, len ? inner : vacio, len);
    return o.err ? 0 : (size_t)(o.p - b);
}

static void start_config(mcmt_t *a, uint32_t nonce)
{
    a->ready = 0;
    if (nonce != NONCE_ONLY_NODES)
        send_my_info(a);
    send_own_nodeinfo(a);
    if (nonce != NONCE_ONLY_NODES) {
        uint8_t b[128], in[64];
        fr_send(a, FR_METADATA, b, metadata_pb(a, b, sizeof(b)));
        for (uint8_t i = 0; i < 8; i++)
            fr_send(a, FR_CHANNEL, b, channel_pb(a, i, b, sizeof(b)));
        for (uint32_t v = 1; v <= 8; v++)
            fr_send(a, FR_CONFIG, b, config_pb(in, config_inner(a, v, in, sizeof(in)), v, b, sizeof(b)));
        for (uint32_t v = 1; v <= 13; v++)
            fr_send(a, FR_MODULE_CONFIG, b, config_pb(0, 0, v, b, sizeof(b)));
    }
    if (nonce != NONCE_ONLY_CONFIG)
        for (int i = 0; i < MC_MAX_CONTACTS; i++)
            if (a->n->contacts[i].used)
                send_contact(a, &a->n->contacts[i]);
    uint8_t b[16];
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_varint(&o, FR_ID, ++a->fr_id);
    pb_varint(&o, FR_CONFIG_COMPLETE, nonce);
    a->send(a->user, b, (size_t)(o.p - b));
    a->ready = 1;
}

/* ------------------------------------------------------------------ administración (lo mínimo) */
static void admin_reply(mcmt_t *a, uint32_t request_id, uint32_t field, const uint8_t *inner, size_t len)
{
    static const uint8_t passkey[8] = {0x6d, 0x63, 0x6d, 0x74, 0, 0, 0, 1};
    uint8_t m[MCMT_MAX - 96], d[MCMT_MAX - 64];
    pb_out_t om = {m, m + sizeof(m), 0};
    static const uint8_t vacio[1] = {0};
    pb_bytes(&om, field, len ? inner : vacio, len);
    pb_bytes(&om, AD_SESSION_PASSKEY, passkey, 8);
    if (om.err)
        return;
    pkt_app_t p;
    memset(&p, 0, sizeof(p));
    p.from = p.to = my_num(a);
    p.id = rnd(a);
    p.rx_time = unix_now(a);
    p.data = d;
    p.data_len = data_pb(d, sizeof(d), PORT_ADMIN, m, (size_t)(om.p - m), request_id);
    if (p.data_len)
        send_packet(a, &p);
}

static int admin_set_channel(mcmt_t *a, const uint8_t *p, size_t len)
{
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    uint32_t idx = 0, role = 0;
    char name[MC_NAME] = "";
    const uint8_t *psk = 0;
    size_t psk_len = 0;
    while (pb_next(&in, &f)) {
        if (f.field == 1 && f.wire == 0) idx = (uint32_t)f.v;
        else if (f.field == 3 && f.wire == 0) role = (uint32_t)f.v;
        else if (f.field == 2 && f.wire == 2) {
            pb_in_t c = {f.data, f.data + f.len, 0};
            pb_field_t g;
            while (pb_next(&c, &g)) {
                if (g.field == 2 && g.wire == 2) { psk = g.data; psk_len = g.len; }
                else if (g.field == 3 && g.wire == 2 && g.len < sizeof(name)) { memcpy(name, g.data, g.len); name[g.len] = 0; }
            }
        }
    }
    if (in.err || idx >= MC_MAX_CHANNELS || (idx == 0 && role != 1))
        return -1;
    if (role == 0) {
        mc_clear_channel(a->n, (uint8_t)idx);
        return 1;
    }
    /* "#nombre" sin clave (o con la clave sacada del nombre): canal público de MeshCore por nombre */
    if (name[0] == '#' && (psk_len == 0 || psk_len == 1))
        return mc_set_hashtag_channel(a->n, (uint8_t)idx, name) == 0 ? 1 : -1;
    if (psk_len != 16 && psk_len != 32)
        return -1;
    return mc_set_channel(a->n, (uint8_t)idx, name[0] ? name : "Canal", psk, psk_len) == 0 ? 1 : -1;
}

static uint8_t handle_admin(mcmt_t *a, const uint8_t *p, size_t len, uint32_t id, int *replied)
{
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    uint8_t b[MCMT_MAX - 128], in2[64];
    int r = 0, changed = 0;
    while (pb_next(&in, &f)) {
        switch (f.field) {
        case AD_GET_OWNER_REQ: {
            pb_out_t o = {b, b + sizeof(b), 0};
            user_pb(&o, my_num(a), a->n->name, a->n->role == MC_ROLE_REPEATER ? ROLE_ROUTER : 0, a->n->pub);
            admin_reply(a, id, AD_GET_OWNER_RESP, b, (size_t)(o.p - b));
            *replied = 1;
            break;
        }
        case AD_GET_CONFIG_REQ:
            if (f.wire == 0 && f.v < 8) {
                uint32_t v = (uint32_t)f.v + 1;
                admin_reply(a, id, AD_GET_CONFIG_RESP, b, config_pb(in2, config_inner(a, v, in2, sizeof(in2)), v, b, sizeof(b)));
            } else {
                admin_reply(a, id, AD_GET_CONFIG_RESP, 0, 0);
            }
            *replied = 1;
            break;
        case AD_GET_MODULE_REQ:
            if (f.wire == 0) {
                admin_reply(a, id, AD_GET_MODULE_RESP, b, config_pb(0, 0, (uint32_t)f.v + 1, b, sizeof(b)));
                *replied = 1;
            }
            break;
        case AD_GET_CHANNEL_REQ:
            if (f.wire == 0 && f.v >= 1 && f.v <= 8) {
                admin_reply(a, id, AD_GET_CHANNEL_RESP, b, channel_pb(a, (uint8_t)(f.v - 1), b, sizeof(b)));
                *replied = 1;
            }
            break;
        case AD_GET_METADATA_REQ:
            admin_reply(a, id, AD_GET_METADATA_RESP, b, metadata_pb(a, b, sizeof(b)));
            *replied = 1;
            break;
        case AD_SET_OWNER:
            if (f.wire == 2) {
                pb_in_t u = {f.data, f.data + f.len, 0};
                pb_field_t g;
                while (pb_next(&u, &g))
                    if (g.field == 2 && g.wire == 2 && g.len && g.len < MC_NAME) {
                        char ln[MC_NAME];
                        memcpy(ln, g.data, g.len);
                        ln[g.len] = 0;
                        if (strcmp(ln, a->n->name)) {
                            mc_set_name(a->n, ln);
                            changed = 1;
                        }
                    }
            }
            break;
        case AD_SET_CHANNEL:
            if (f.wire == 2) {
                r = admin_set_channel(a, f.data, f.len);
                if (r > 0) changed = 1;
            }
            break;
        case AD_REMOVE_NODE:
            if (f.wire == 0) {
                uint8_t k[4] = {(uint8_t)(f.v >> 24), (uint8_t)(f.v >> 16), (uint8_t)(f.v >> 8), (uint8_t)f.v};
                int ci = mc_contact_by_pub(a->n, k, 4);
                if (ci >= 0) { mc_contact_forget(a->n, ci); changed = 1; }
            }
            break;
        default:   /* set_config, módulos, reinicios...: se aceptan sin hacer nada (la radio la manda mcd) */
            break;
        }
        if (r < 0)
            return ERR_BAD_REQUEST;
    }
    if (changed && a->changed)
        a->changed(a->user);
    return in.err ? ERR_BAD_REQUEST : 0;
}

/* ------------------------------------------------------------------ paquetes de la app */
static void map_add(mcmt_t *a, uint32_t mc_id, uint32_t app_id, uint8_t ch, uint8_t bcast)
{
    a->map[a->map_pos].mc_id = mc_id;
    a->map[a->map_pos].app_id = app_id;
    a->map[a->map_pos].ch = ch;
    a->map[a->map_pos].bcast = bcast;
    a->map[a->map_pos].used = 1;
    a->map_pos = (uint8_t)((a->map_pos + 1) % MCMT_MAP);
}

static void handle_packet(mcmt_t *a, const uint8_t *p, size_t len)
{
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    uint32_t to = 0, id = 0, ch = 0;
    uint8_t want_ack = 0, encrypted = 0;
    const uint8_t *data = 0;
    size_t dlen = 0;
    while (pb_next(&in, &f)) {
        switch (f.field) {
        case 2: if (f.wire == 5) to = (uint32_t)f.v; break;
        case 3: if (f.wire == 0) ch = (uint32_t)f.v; break;
        case 4: if (f.wire == 2) { data = f.data; dlen = f.len; } break;
        case 5: encrypted = 1; break;
        case 6: if (f.wire == 5) id = (uint32_t)f.v; break;
        case 10: if (f.wire == 0) want_ack = f.v != 0; break;
        default: break;
        }
    }
    if (in.err || encrypted || !data) {
        send_queue_status(a, 1, id);
        return;
    }
    uint32_t port = 0;
    const uint8_t *payload = 0;
    size_t plen = 0;
    pb_in_t din = {data, data + dlen, 0};
    while (pb_next(&din, &f)) {
        if (f.field == 1 && f.wire == 0) port = (uint32_t)f.v;
        else if (f.field == 2 && f.wire == 2) { payload = f.data; plen = f.len; }
    }
    if (din.err) {
        send_queue_status(a, 1, id);
        return;
    }
    if (to == my_num(a) || to == 0) {   /* para el propio nodo: posición del móvil o administración */
        send_queue_status(a, 0, id);
        if (port == PORT_POSITION && payload) {
            pb_in_t pi = {payload, payload + plen, 0};
            int32_t lat = 0, lon = 0;
            int has = 0;
            while (pb_next(&pi, &f)) {
                if (f.field == 1 && f.wire == 5) { lat = (int32_t)(uint32_t)f.v; has |= 1; }
                else if (f.field == 2 && f.wire == 5) { lon = (int32_t)(uint32_t)f.v; has |= 2; }
            }
            if (!pi.err && has == 3 && (lat || lon))
                mc_set_position(a->n, lat / 10, lon / 10, 1);
        } else if (port == PORT_ADMIN) {
            int replied = 0;
            uint8_t err = handle_admin(a, payload ? payload : (const uint8_t *)"", plen, id, &replied);
            if (id && !replied)
                send_routing(a, my_num(a), id, err, 0);
        }
        return;
    }
    if (ch >= MC_MAX_CHANNELS)   /* el "canal" 8 de la app para los directos con PKI */
        ch = 0;
    uint8_t err = 0;
    uint32_t sent = 0;
    if (to == BCAST) {
        if (port == PORT_TEXT && payload) {
            char t[MC_MAX_TEXT + 1];
            if (plen > MC_MAX_TEXT) err = MC_ERR_TOO_LARGE;
            else {
                memcpy(t, payload, plen);
                t[plen] = 0;
                sent = mc_send_channel_text(a->n, (uint8_t)ch, t, want_ack, &err);
            }
        } else if ((port == PORT_PRIVATE || port == PORT_WAYPOINT) && payload) {
            uint8_t w[MC_MAX_PAYLOAD + MCMT_DATA_HDR];
            if (plen > MC_MAX_PAYLOAD)
                err = MC_ERR_TOO_LARGE;
            else
                sent = mc_send_channel_data(a->n, (uint8_t)ch, port == PORT_PRIVATE ? MCMT_DATA_PRIVATE : MCMT_DATA_WAYPOINT,
                                            w, mcmt_data_wrap(my_num(a), payload, plen, w), want_ack, &err);
        } else if (port == PORT_POSITION || port == PORT_NODEINFO) {
            send_queue_status(a, 0, id);   /* en MeshCore van en el anuncio: se acepta sin mandar nada */
            if (id && want_ack)
                send_routing(a, my_num(a), id, 0, (uint8_t)ch);
            return;
        } else {
            err = MC_ERR_NO_CHANNEL;   /* puerto que no existe en MeshCore */
        }
    } else {
        uint8_t k[4] = {(uint8_t)(to >> 24), (uint8_t)(to >> 16), (uint8_t)(to >> 8), (uint8_t)to};
        int ci = mc_contact_by_pub(a->n, k, 4);
        if (ci < 0)
            err = MC_ERR_UNKNOWN_CONTACT;
        else if (port != PORT_TEXT || !payload || plen > MC_MAX_TEXT)
            err = port != PORT_TEXT ? MC_ERR_NO_CHANNEL : MC_ERR_TOO_LARGE;   /* en directo, sólo texto */
        else {
            char t[MC_MAX_TEXT + 1];
            memcpy(t, payload, plen);
            t[plen] = 0;
            sent = mc_send_text(a->n, ci, t, &err);
        }
    }
    send_queue_status(a, sent ? 0 : err, id);
    if (sent && id)
        map_add(a, sent, id, (uint8_t)ch, to == BCAST);
    else if (!sent && id)
        send_routing(a, my_num(a), id, err ? err : MC_ERR_NO_ROUTE, (uint8_t)ch);
}

void mcmt_init(mcmt_t *a, mc_t *n, void (*send)(void *, const uint8_t *, size_t), uint32_t (*unix_time)(void *),
               void *user)
{
    memset(a, 0, sizeof(*a));
    a->n = n;
    a->send = send;
    a->unix_time = unix_time;
    a->user = user;
}

void mcmt_toradio(mcmt_t *a, const uint8_t *msg, size_t len)
{
    pb_in_t in = {msg, msg + len, 0};
    pb_field_t f;
    while (pb_next(&in, &f)) {
        if (f.field == TR_PACKET && f.wire == 2)
            handle_packet(a, f.data, f.len);
        else if (f.field == TR_WANT_CONFIG && f.wire == 0)
            start_config(a, (uint32_t)f.v);
        else if (f.field == TR_DISCONNECT && f.wire == 0 && f.v) {
            a->ready = 0;
            a->closed = 1;
        } else if (f.field == TR_HEARTBEAT && f.wire == 2) {
            send_queue_status(a, 0, 0);
        }
    }
}

void mcmt_event(mcmt_t *a, const mc_event_t *ev)
{
    if (!a->ready)
        return;
    mc_t *n = a->n;
    const mc_pkt_t *k = &ev->pkt;
    uint8_t d[MCMT_MAX - 64];
    pkt_app_t p;
    memset(&p, 0, sizeof(p));
    p.id = ((uint32_t)k->hash[0] << 24) | ((uint32_t)k->hash[1] << 16) | ((uint32_t)k->hash[2] << 8) | k->hash[3];
    p.rx_time = unix_now(a);
    p.rssi = k->rssi;
    p.snr = k->snr;
    p.has_rx = 1;
    p.hop_start = k->hops == 0xFF ? 0 : k->hops;
    switch (ev->type) {
    case MC_EV_ADVERT:
        send_contact(a, ev->u.advert.c);
        return;
    case MC_EV_TEXT:
        if (k->channel < 0) {   /* directo */
            const mc_contact_t *c = mc_contact(n, k->contact);
            if (!c)
                return;
            p.from = mc_short_id(c->pub);
            p.to = my_num(a);
            p.pki = 1;
            p.public_key = c->pub;
            p.data_len = data_pb(d, sizeof(d), PORT_TEXT, ev->u.text, strlen(ev->u.text), 0);
        } else {
            const char *body;
            char name[MC_NAME];
            p.from = mcmt_sender_num(n, ev->u.text, &body, name, sizeof(name));
            if (!p.from)
                p.from = 0x4D000000u;   /* sin "nombre: ": remitente desconocido */
            else if ((p.from >> 24) == 0x4D && mc_contact_by_pub(n, (const uint8_t[]){0x4D, (uint8_t)(p.from >> 16),
                                                                                       (uint8_t)(p.from >> 8),
                                                                                       (uint8_t)p.from}, 4) < 0)
                send_name_node(a, p.from, name);
            p.to = BCAST;
            p.channel = (uint8_t)k->channel;
            p.data_len = data_pb(d, sizeof(d), PORT_TEXT, body, strlen(body), 0);
        }
        break;
    case MC_EV_DATA:
    {
        const uint8_t *pl;
        size_t pll;
        if (ev->u.data.type != MCMT_DATA_PRIVATE && ev->u.data.type != MCMT_DATA_WAYPOINT)
            return;
        p.from = mcmt_data_unwrap(ev->u.data.data, ev->u.data.len, &pl, &pll);
        if (!p.from)
            return;
        p.to = BCAST;
        p.channel = (uint8_t)k->channel;
        p.data_len = data_pb(d, sizeof(d), ev->u.data.type == MCMT_DATA_PRIVATE ? PORT_PRIVATE : PORT_WAYPOINT, pl, pll, 0);
        break;
    }
    case MC_EV_ACK:
        for (int i = 0; i < MCMT_MAP; i++)
            if (a->map[i].used && a->map[i].mc_id == ev->u.ack.id) {
                const mc_contact_t *c = mc_contact(n, ev->u.ack.contact);
                /* confirmado por el destinatario: from = él; ACK implícito o fallo: from = nosotros */
                uint32_t from = c && !ev->u.ack.implicit && !ev->u.ack.error ? mc_short_id(c->pub) : my_num(a);
                uint8_t err = ev->u.ack.error;
                if (a->map[i].bcast && err == MC_ERR_MAX_RETRANSMIT)
                    err = 0;   /* canal sin repetición oída: enviado, no confirmado (ver api_mc_mt.h) */
                send_routing(a, from, a->map[i].app_id, err, a->map[i].ch);
                a->map[i].used = 0;
            }
        return;
    default:
        return;
    }
    p.data = d;
    if (p.data_len)
        send_packet(a, &p);
}

/* ------------------------------------------------------------------ marco de StreamAPI */
void mcmt_stream_init(mcmt_stream_t *s) { memset(s, 0, sizeof(*s)); }

int mcmt_stream_push(mcmt_stream_t *s, uint8_t b, const uint8_t **msg, size_t *len)
{
    switch (s->st) {
    case 0:
        if (b == 0x94) s->st = 1;
        return 0;
    case 1:
        s->st = b == 0xC3 ? 2 : (b == 0x94 ? 1 : 0);
        return 0;
    case 2:
        s->need = (uint16_t)(b << 8);
        s->st = 3;
        return 0;
    case 3:
        s->need |= b;
        s->n = 0;
        if (s->need == 0 || s->need > MCMT_MAX) {
            s->st = 0;
            return 0;
        }
        s->st = 4;
        return 0;
    default:
        s->buf[s->n++] = b;
        if (s->n < s->need)
            return 0;
        s->st = 0;
        *msg = s->buf;
        *len = s->n;
        return 1;
    }
}

size_t mcmt_stream_frame(const uint8_t *msg, size_t len, uint8_t *out)
{
    out[0] = 0x94;
    out[1] = 0xC3;
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    memcpy(out + 4, msg, len);
    return len + 4;
}
