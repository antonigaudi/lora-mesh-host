/* API de cliente de Meshtastic sobre el núcleo. Ver include/api_mt.h. GPL-3.0-or-later. */
#include "api_mt.h"
#include "pb.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

/* Campos (meshtastic/mesh.proto, config.proto, channel.proto, module_config.proto de la 2.8.4) */
enum { TR_PACKET = 1, TR_WANT_CONFIG = 3, TR_DISCONNECT = 4, TR_HEARTBEAT = 7 };
enum {
    FR_ID = 1, FR_PACKET = 2, FR_MY_INFO = 3, FR_NODE_INFO = 4, FR_CONFIG = 5, FR_CONFIG_COMPLETE = 7,
    FR_MODULE_CONFIG = 9, FR_CHANNEL = 10, FR_QUEUE_STATUS = 11, FR_METADATA = 13
};
#define NONCE_ONLY_CONFIG 69420
#define NONCE_ONLY_NODES 69421
#define DEVICESTATE_VERSION 25
#define MIN_APP_VERSION 30200
#define NODEINFO_BROADCAST_SECS 10800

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

static uint32_t unix_now(mtapi_t *a) { return a->unix_time ? a->unix_time(a->user) : 0; }

static uint16_t hw_model(const nucleo_t *n)
{
    /* HardwareModel: HELTEC_V2_0 = 5, HELTEC_V2_1 = 10, PRIVATE_HW = 255 */
    return n->board == MP_BOARD_HELTEC_V2_0 ? 5 : n->board == MP_BOARD_HELTEC_V2_1 ? 10 : 255;
}

/* FromRadio { id = 1, <field> = inner } */
static void fr_send(mtapi_t *a, uint32_t field, const uint8_t *inner, size_t len)
{
    uint8_t b[MTAPI_MAX];
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_varint(&o, FR_ID, ++a->fr_id);
    static const uint8_t vacio[1] = {0};
    pb_bytes(&o, field, len ? inner : vacio, len);
    if (!o.err)
        a->send(a->user, b, (size_t)(o.p - b));
}

/* ------------------------------------------------------------------ paquetes hacia la app */
typedef struct {
    uint32_t from, to, id, rx_time;
    uint8_t channel, hop_limit, hop_start, want_ack, next_hop, relay;
    int16_t rssi;
    float snr;
    uint8_t has_rx, pki;
    const uint8_t *public_key;   /* con pki: la clave del remitente (MeshPacket.public_key) */
    const uint8_t *data;
    size_t data_len;
} pkt_app_t;

static void send_packet(mtapi_t *a, const pkt_app_t *p)
{
    uint8_t b[MTAPI_MAX - 16];
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_fixed32(&o, 1, p->from);
    pb_fixed32(&o, 2, p->to);
    if (p->channel)
        pb_varint(&o, 3, p->channel);
    pb_bytes(&o, 4, p->data, p->data_len);   /* decoded: el Data tal cual, ya descifrado */
    pb_fixed32(&o, 6, p->id);
    if (p->rx_time)
        pb_fixed32(&o, 7, p->rx_time);
    if (p->has_rx) {
        put_float(&o, 8, p->snr);
        pb_varint(&o, 12, (uint64_t)(int64_t)p->rssi);   /* int32 negativo: varint de 10 bytes */
    }
    if (p->hop_limit)
        pb_varint(&o, 9, p->hop_limit);
    if (p->want_ack)
        pb_varint(&o, 10, 1);
    if (p->hop_start)
        pb_varint(&o, 15, p->hop_start);
    if (p->next_hop)
        pb_varint(&o, 18, p->next_hop);
    if (p->public_key)
        pb_bytes(&o, 16, p->public_key, 32);
    if (p->pki)
        pb_varint(&o, 17, 1);
    if (p->relay)
        pb_varint(&o, 19, p->relay);
    if (!o.err)
        fr_send(a, FR_PACKET, b, (size_t)(o.p - b));
}

/* Routing generado aquí (ACK implícito, fallo de envío): como MeshService lo entrega al teléfono */
static void send_local_routing(mtapi_t *a, uint32_t request_id, uint8_t error, uint8_t ch)
{
    uint8_t routing[2] = {0x18, error};
    uint8_t d[24];
    pb_out_t o = {d, d + sizeof(d), 0};
    pb_varint(&o, 1, PORT_ROUTING);
    pb_bytes(&o, 2, routing, 2);
    pb_fixed32(&o, 6, request_id);
    pkt_app_t p;
    memset(&p, 0, sizeof(p));
    p.from = a->n->my_num;
    p.to = a->n->my_num;
    p.id = a->n->io.random32(a->n->io.user);
    p.rx_time = unix_now(a);
    p.channel = ch;
    p.data = d;
    p.data_len = (size_t)(o.p - d);
    send_packet(a, &p);
}

static void send_queue_status(mtapi_t *a, int32_t res, uint32_t id)
{
    uint8_t b[24];
    pb_out_t o = {b, b + sizeof(b), 0};
    if (res)
        pb_varint(&o, 1, (uint64_t)(int64_t)res);
    pb_varint(&o, 2, (uint64_t)nucleo_tx_free(a->n));
    pb_varint(&o, 3, NUCLEO_RELIABLE);
    if (id)
        pb_varint(&o, 4, id);
    fr_send(a, FR_QUEUE_STATUS, b, (size_t)(o.p - b));
}

/* ------------------------------------------------------------------ configuración inicial (PhoneAPI) */
static void user_pb(pb_out_t *o, uint32_t num, const char *ln, const char *sn, uint16_t hw, const uint8_t *mac, int role,
                    const uint8_t *pubkey)
{
    char id[12];
    snprintf(id, sizeof(id), "!%08x", (unsigned)num);
    pb_string(o, 1, id);
    pb_string(o, 2, ln);
    pb_string(o, 3, sn);
    if (mac)
        pb_bytes(o, 4, mac, 6);
    if (hw)
        pb_varint(o, 5, hw);
    if (role > 0)
        pb_varint(o, 7, (uint64_t)role);
    if (pubkey)
        pb_bytes(o, 8, pubkey, 32);
}

static void send_my_info(mtapi_t *a)
{
    nucleo_t *n = a->n;
    uint8_t b[96];
    pb_out_t o = {b, b + sizeof(b), 0};
    int cnt = 1;
    for (int i = 0; i < NUCLEO_MAX_NODES; i++)
        cnt += n->nodes[i].used;
    pb_varint(&o, 1, n->my_num);
    pb_varint(&o, 11, MIN_APP_VERSION);
    pb_bytes(&o, 12, n->mac, 6);           /* device_id */
    pb_string(&o, 13, MTAPI_PIO_ENV);
    pb_varint(&o, 15, (uint64_t)cnt);
    fr_send(a, FR_MY_INFO, b, (size_t)(o.p - b));
}

static void send_own_nodeinfo(mtapi_t *a)
{
    nucleo_t *n = a->n;
    uint8_t u[128], b[256];
    pb_out_t ou = {u, u + sizeof(u), 0};
    user_pb(&ou, n->my_num, n->long_name, n->short_name, hw_model(n), n->mac, n->role, n->has_keys ? n->pub_key : 0);
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_varint(&o, 1, n->my_num);
    put_sub(&o, 2, u, &ou);
    if (n->pos.has) {   /* nuestra posición (fija o la del host), exacta: es para nuestra propia app */
        uint8_t ps[48];
        pb_out_t op = {ps, ps + sizeof(ps), 0};
        pb_fixed32(&op, 1, (uint32_t)n->pos.lat_i);
        pb_fixed32(&op, 2, (uint32_t)n->pos.lon_i);
        if (n->pos.alt)
            pb_varint(&op, 3, (uint64_t)(int64_t)n->pos.alt);
        if (n->pos.time)
            pb_fixed32(&op, 4, n->pos.time);
        put_sub(&o, 3, ps, &op);
    } else {
        /* sin posición: una vacía, para que la app olvide la que guardó de antes (si no la nombramos, la mantiene) */
        uint8_t ps[1];
        pb_out_t op = {ps, ps + sizeof(ps), 0};
        put_sub(&o, 3, ps, &op);
    }
    if (unix_now(a))
        pb_fixed32(&o, 5, unix_now(a));
    fr_send(a, FR_NODE_INFO, b, (size_t)(o.p - b));
}

static void send_node(mtapi_t *a, const nucleo_node_t *nd)
{
    nucleo_t *n = a->n;
    uint8_t u[128], ps[48], b[256];
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_varint(&o, 1, nd->num);
    if (nd->has_user) {
        pb_out_t ou = {u, u + sizeof(u), 0};
        user_pb(&ou, nd->num, nd->long_name, nd->short_name, nd->hw_model, 0, 0, nd->has_key ? nd->public_key : 0);
        put_sub(&o, 2, u, &ou);
    }
    if (nd->has_pos) {
        pb_out_t op = {ps, ps + sizeof(ps), 0};
        pb_fixed32(&op, 1, (uint32_t)nd->lat_i);
        pb_fixed32(&op, 2, (uint32_t)nd->lon_i);
        if (nd->alt)
            pb_varint(&op, 3, (uint64_t)(int64_t)nd->alt);
        if (nd->pos_time)
            pb_fixed32(&op, 4, nd->pos_time);
        put_sub(&o, 3, ps, &op);
    }
    put_float(&o, 4, nd->snr);
    uint32_t t = unix_now(a);
    if (t) {
        uint32_t hace = (n->io.now_ms(n->io.user) - nd->last_heard_ms) / 1000;
        pb_fixed32(&o, 5, t > hace ? t - hace : 0);
    }
    if (nd->channel)
        pb_varint(&o, 7, nd->channel);
    if (nd->hops_away != 0xFF)
        pb_varint(&o, 9, nd->hops_away);
    fr_send(a, FR_NODE_INFO, b, (size_t)(o.p - b));
}

/* DeviceMetadata */
static size_t metadata_pb(const nucleo_t *n, uint8_t *b, size_t cap)
{
    pb_out_t o = {b, b + cap, 0};
    pb_string(&o, 1, MTAPI_FW_VERSION);
    pb_varint(&o, 2, DEVICESTATE_VERSION);
    if (n->role)
        pb_varint(&o, 7, n->role);
    pb_varint(&o, 9, hw_model(n));
    if (n->has_keys)
        pb_varint(&o, 11, 1);   /* hasPKC */
    return o.err ? 0 : (size_t)(o.p - b);
}

static void send_metadata(mtapi_t *a)
{
    uint8_t b[64];
    fr_send(a, FR_METADATA, b, metadata_pb(a->n, b, sizeof(b)));
}

/* Channel { index = 1, settings = 2 { psk = 2, name = 3 }, role = 3 } */
static size_t channel_pb(const nucleo_t *n, uint8_t i, uint8_t *b, size_t cap)
{
    const nucleo_channel_t *c = &n->ch[i];
    uint8_t s[96];
    pb_out_t os = {s, s + sizeof(s), 0};
    if (c->used) {
        pb_bytes(&os, 2, c->psk_len ? c->psk : (const uint8_t *)"", c->psk_len);
        if (c->name[0])
            pb_string(&os, 3, c->name);
        if (c->pos_precision) {   /* module_settings { position_precision = 1 } */
            uint8_t ms[8];
            pb_out_t om = {ms, ms + sizeof(ms), 0};
            pb_varint(&om, 1, c->pos_precision);
            put_sub(&os, 7, ms, &om);
        }
    }
    pb_out_t o = {b, b + cap, 0};
    if (i)
        pb_varint(&o, 1, i);
    put_sub(&o, 2, s, &os);
    /* Channel.Role: DISABLED = 0, PRIMARY = 1, SECONDARY = 2 */
    uint8_t role = !c->used ? 0 : i == 0 ? 1 : 2;
    if (role)
        pb_varint(&o, 3, role);
    return o.err ? 0 : (size_t)(o.p - b);
}

static void send_channels(mtapi_t *a)
{
    for (uint8_t i = 0; i < NUCLEO_MAX_CHANNELS; i++) {
        uint8_t b[128];
        fr_send(a, FR_CHANNEL, b, channel_pb(a->n, i, b, sizeof(b)));
    }
}

/* Contenido de cada variante de Config (device = 1 ... security = 8); las demás, vacías (valores por defecto) */
static size_t config_inner(const nucleo_t *n, uint32_t variant, uint8_t *b, size_t cap)
{
    pb_out_t o = {b, b + cap, 0};
    switch (variant) {
    case 1:   /* DeviceConfig { role = 1, node_info_broadcast_secs = 7 } */
        if (n->role)
            pb_varint(&o, 1, n->role);
        pb_varint(&o, 7, NODEINFO_BROADCAST_SECS);
        break;
    case 2:   /* PositionConfig { position_broadcast_secs = 1, position_broadcast_smart_enabled = 2, fixed_position = 3 } */
        if (n->pos_interval_s)
            pb_varint(&o, 1, n->pos_interval_s);
        if (n->pos_smart)
            pb_varint(&o, 2, 1);
        if (n->pos.fixed)
            pb_varint(&o, 3, 1);
        break;
    case 6:   /* LoRaConfig { use_preset = 1, modem_preset = 2, region = 7, hop_limit = 8, tx_enabled = 9, tx_power = 10 } */
        pb_varint(&o, 1, 1);
        if (n->preset)
            pb_varint(&o, 2, n->preset);
        pb_varint(&o, 7, n->region);
        pb_varint(&o, 8, n->hop_limit);
        pb_varint(&o, 9, 1);
        pb_varint(&o, 10, (uint64_t)(int64_t)n->power_dbm);
        break;
    case 8:   /* SecurityConfig { public_key = 1 }: la privada no sale del host */
        if (n->has_keys)
            pb_bytes(&o, 1, n->pub_key, 32);
        break;
    default:
        break;
    }
    return o.err ? 0 : (size_t)(o.p - b);
}

/* Config { <variante> = mensaje } (también ModuleConfig, siempre vacío) */
static size_t config_pb(const uint8_t *inner, size_t len, uint32_t variant, uint8_t *b, size_t cap)
{
    pb_out_t o = {b, b + cap, 0};
    static const uint8_t vacio[1] = {0};
    pb_bytes(&o, variant, len ? inner : vacio, len);
    return o.err ? 0 : (size_t)(o.p - b);
}

static void send_configs(mtapi_t *a)
{
    uint8_t in[64], b[96];
    /* device = 1, position = 2, power = 3, network = 4, display = 5, lora = 6, bluetooth = 7, security = 8 */
    for (uint32_t v = 1; v <= 8; v++)
        fr_send(a, FR_CONFIG, b, config_pb(in, config_inner(a->n, v, in, sizeof(in)), v, b, sizeof(b)));
    /* ModuleConfig: mqtt = 1 ... paxcounter = 13, todos con los valores por defecto (desactivados) */
    for (uint32_t v = 1; v <= 13; v++)
        fr_send(a, FR_MODULE_CONFIG, b, config_pb(0, 0, v, b, sizeof(b)));
}

static void send_config_complete(mtapi_t *a, uint32_t nonce)
{
    uint8_t b[16];
    pb_out_t o = {b, b + sizeof(b), 0};
    pb_varint(&o, FR_ID, ++a->fr_id);
    pb_varint(&o, FR_CONFIG_COMPLETE, nonce);
    a->send(a->user, b, (size_t)(o.p - b));
}

static void start_config(mtapi_t *a, uint32_t nonce)
{
    nucleo_t *n = a->n;
    a->ready = 0;
    if (nonce != NONCE_ONLY_NODES)
        send_my_info(a);
    send_own_nodeinfo(a);
    if (nonce != NONCE_ONLY_NODES) {
        send_metadata(a);
        send_channels(a);
        send_configs(a);
    }
    if (nonce != NONCE_ONLY_CONFIG)
        for (int i = 0; i < NUCLEO_MAX_NODES; i++)
            if (n->nodes[i].used && n->nodes[i].num != n->my_num)
                send_node(a, &n->nodes[i]);
    send_config_complete(a, nonce);
    a->ready = 1;
}

/* ------------------------------------------------------------------ administración (AdminModule del firmware) */
enum {
    AD_GET_CHANNEL_REQ = 1, AD_GET_CHANNEL_RESP = 2, AD_GET_OWNER_REQ = 3, AD_GET_OWNER_RESP = 4,
    AD_GET_CONFIG_REQ = 5, AD_GET_CONFIG_RESP = 6, AD_GET_MODULE_REQ = 7, AD_GET_MODULE_RESP = 8,
    AD_GET_METADATA_REQ = 12, AD_GET_METADATA_RESP = 13,
    AD_SET_OWNER = 32, AD_SET_CHANNEL = 33, AD_SET_CONFIG = 34, AD_SET_MODULE = 35, AD_REMOVE_NODE = 38,
    AD_SET_FIXED_POSITION = 41, AD_REMOVE_FIXED_POSITION = 42,
    AD_BEGIN_EDIT = 64, AD_COMMIT_EDIT = 65, AD_REBOOT = 97, AD_SHUTDOWN = 98, AD_NODEDB_RESET = 100,
    AD_SESSION_PASSKEY = 101
};
#define CONFIG_TYPE_SESSIONKEY 8

static void logf_api(mtapi_t *a, const char *fmt, ...);

/* Respuesta al teléfono: MeshPacket de nosotros a nosotros, Data { ADMIN_APP, AdminMessage, request_id } */
static void admin_reply(mtapi_t *a, uint32_t request_id, uint32_t field, const uint8_t *inner, size_t len)
{
    nucleo_t *n = a->n;
    if (!a->has_passkey) {   /* session_passkey: la app la guarda para administrar nodos remotos; aquí no se exige */
        for (int i = 0; i < 8; i += 4) {
            uint32_t r = n->io.random32(n->io.user);
            memcpy(a->passkey + i, &r, 4);
        }
        a->has_passkey = 1;
    }
    uint8_t m[MTAPI_MAX - 96], d[MTAPI_MAX - 64];
    pb_out_t om = {m, m + sizeof(m), 0};
    static const uint8_t vacio[1] = {0};
    pb_bytes(&om, field, len ? inner : vacio, len);
    pb_bytes(&om, AD_SESSION_PASSKEY, a->passkey, 8);
    pb_out_t od = {d, d + sizeof(d), 0};
    pb_varint(&od, 1, PORT_ADMIN);
    put_sub(&od, 2, m, &om);
    pb_fixed32(&od, 6, request_id);
    if (od.err)
        return;
    pkt_app_t p;
    memset(&p, 0, sizeof(p));
    p.from = n->my_num;
    p.to = n->my_num;
    p.id = n->io.random32(n->io.user);
    p.rx_time = unix_now(a);
    p.data = d;
    p.data_len = (size_t)(od.p - d);
    send_packet(a, &p);
}

static void config_changed(mtapi_t *a)
{
    a->dirty = 1;
    if (!a->editing && a->changed) {
        a->dirty = 0;
        a->changed(a->user);
    }
}

static void copy_field(char *dst, size_t cap, const pb_field_t *f)
{
    size_t l = f->len < cap - 1 ? f->len : cap - 1;
    memcpy(dst, f->data, l);
    dst[l] = 0;
}

/* set_owner: User { long_name = 2, short_name = 3 } */
static int admin_set_owner(mtapi_t *a, const uint8_t *p, size_t len)
{
    nucleo_t *n = a->n;
    char ln[sizeof(n->long_name)], sn[sizeof(n->short_name)];
    strcpy(ln, n->long_name);
    strcpy(sn, n->short_name);
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    while (pb_next(&in, &f)) {
        if (f.field == 2 && f.wire == 2 && f.len) copy_field(ln, sizeof(ln), &f);
        else if (f.field == 3 && f.wire == 2 && f.len) copy_field(sn, sizeof(sn), &f);
    }
    if (in.err)
        return -1;
    if (!strcmp(ln, n->long_name) && !strcmp(sn, n->short_name))
        return 0;
    nucleo_set_owner(n, ln, sn);
    logf_api(a, "la app cambia el nombre: %s (%s)", ln, sn);
    if (n->configured)
        nucleo_send_nodeinfo(n, NUCLEO_BROADCAST, 0);   /* MeshService::reloadOwner: que lo sepa la red */
    return 1;
}

/* Position { latitude_i = 1 sfixed32, longitude_i = 2 sfixed32, altitude = 3, time = 4 fixed32 }. 0 si trae lat/lon. */
static int parse_position(const uint8_t *p, size_t len, int32_t *lat, int32_t *lon, int32_t *alt, uint32_t *time)
{
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    int has = 0;
    *lat = *lon = *alt = 0;
    *time = 0;
    while (pb_next(&in, &f)) {
        if (f.field == 1 && f.wire == 5) { *lat = (int32_t)(uint32_t)f.v; has |= 1; }
        else if (f.field == 2 && f.wire == 5) { *lon = (int32_t)(uint32_t)f.v; has |= 2; }
        else if (f.field == 3 && f.wire == 0) *alt = (int32_t)(int64_t)f.v;
        else if (f.field == 4 && f.wire == 5) *time = (uint32_t)f.v;
    }
    return !in.err && has == 3 && (*lat || *lon) ? 0 : -1;
}

/* set_config: Config { device = 1 { role = 1 }, position = 2, lora = 6 { ... } }; el resto se acepta y no se usa */
static int admin_set_config(mtapi_t *a, const uint8_t *p, size_t len)
{
    nucleo_t *n = a->n;
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    int changed = 0;
    while (pb_next(&in, &f)) {
        if (f.wire != 2)
            continue;
        pb_in_t c = {f.data, f.data + f.len, 0};
        pb_field_t g;
        if (f.field == 1) {
            uint32_t role = 0;   /* proto3: sin el campo = CLIENT */
            while (pb_next(&c, &g))
                if (g.field == 1 && g.wire == 0) role = (uint32_t)g.v;
            if (role > NUCLEO_ROLE_ROUTER) {
                logf_api(a, "rol %u no admitido (sólo CLIENT, CLIENT_MUTE, ROUTER)", (unsigned)role);
                return -1;
            }
            if (role != n->role) {
                nucleo_set_role(n, (nucleo_role_t)role, n->hop_limit);
                changed = 1;
            }
        } else if (f.field == 2) {
            uint32_t secs = 0, smart = 0, fixed = 0;
            while (pb_next(&c, &g)) {
                if (g.wire != 0) continue;
                if (g.field == 1) secs = (uint32_t)g.v;
                else if (g.field == 2) smart = g.v != 0;
                else if (g.field == 3) fixed = g.v != 0;
            }
            if (c.err)
                return -1;
            if (secs != n->pos_interval_s || smart != n->pos_smart) {
                nucleo_set_position_interval(n, secs, (uint8_t)smart);
                changed = 1;
            }
            if (!fixed && n->pos.fixed) {          /* se quita la fija: vuelve a valer el GPS del host */
                nucleo_clear_fixed_position(n);
                changed = 1;
            } else if (fixed && !n->pos.fixed && n->pos.has) {   /* se fija donde está ahora (como el firmware) */
                nucleo_set_position(n, n->pos.lat_i, n->pos.lon_i, n->pos.alt, n->pos.time, 1);
                changed = 1;
            }
        } else if (f.field == 6) {
            uint32_t use_preset = 0, preset = 0, region = 0, hops = 0;
            int32_t power = 0;
            while (pb_next(&c, &g)) {
                if (g.wire != 0) continue;
                switch (g.field) {
                case 1: use_preset = (uint32_t)g.v; break;
                case 2: preset = (uint32_t)g.v; break;
                case 7: region = (uint32_t)g.v; break;
                case 8: hops = (uint32_t)g.v; break;
                case 10: power = (int32_t)(int64_t)g.v; break;
                default: break;
                }
            }
            if (c.err)
                return -1;
            if (!use_preset || !nucleo_preset_valid(preset) || !nucleo_region_valid(region)) {
                logf_api(a, "LoRa no admitida: preset %u%s, región %u", (unsigned)preset,
                         use_preset ? "" : " (a medida)", (unsigned)region);
                return -1;
            }
            if (power <= 0 || power > 30)
                power = 20;   /* 0 = la de por defecto; el módem la recorta al límite legal de la sub-banda */
            if (hops < 1 || hops > 7)
                hops = 3;
            if (hops != n->hop_limit) {
                nucleo_set_role(n, n->role, (uint8_t)hops);
                changed = 1;
            }
            if (region != n->region || preset != n->preset || power != n->power_dbm) {
                nucleo_set_radio(n, (nucleo_region_t)region, (nucleo_preset_t)preset, (int8_t)power);
                logf_api(a, "la app cambia la radio: región %u, %s, %d dBm", (unsigned)region,
                         nucleo_preset_name(n->preset), (int)power);
                changed = 1;
            }
        }
    }
    return in.err ? -1 : changed;
}

/* set_channel: Channel { index = 1, settings = 2 { psk = 2, name = 3 }, role = 3 } */
static int admin_set_channel(mtapi_t *a, const uint8_t *p, size_t len)
{
    nucleo_t *n = a->n;
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    uint32_t idx = 0, role = 0;
    char name[sizeof(n->ch[0].name)] = "";
    const uint8_t *psk = (const uint8_t *)"";
    size_t psk_len = 0;
    uint32_t prec = 0;   /* proto3: sin module_settings = 0 = no se manda posición por este canal (como el firmware) */
    while (pb_next(&in, &f)) {
        if (f.field == 1 && f.wire == 0) idx = (uint32_t)f.v;
        else if (f.field == 3 && f.wire == 0) role = (uint32_t)f.v;
        else if (f.field == 2 && f.wire == 2) {
            pb_in_t c = {f.data, f.data + f.len, 0};
            pb_field_t g;
            while (pb_next(&c, &g)) {
                if (g.field == 2 && g.wire == 2) { psk = g.data; psk_len = g.len; }
                else if (g.field == 3 && g.wire == 2) {
                    if (g.len >= sizeof(name)) return -1;
                    copy_field(name, sizeof(name), &g);
                } else if (g.field == 7 && g.wire == 2) {
                    pb_in_t m = {g.data, g.data + g.len, 0};
                    pb_field_t h;
                    while (pb_next(&m, &h))
                        if (h.field == 1 && h.wire == 0) prec = h.v > 32 ? 32 : (uint32_t)h.v;
                }
            }
            if (c.err) return -1;
        }
    }
    if (in.err || idx >= NUCLEO_MAX_CHANNELS || (idx == 0 && role != 1) || (idx > 0 && role == 1))
        return -1;
    if (role == 0) {
        if (!n->ch[idx].used)
            return 0;
        nucleo_disable_channel(n, (uint8_t)idx);
    } else {
        const nucleo_channel_t *c = &n->ch[idx];
        if (c->used && !strcmp(c->name, name) && c->psk_len == psk_len && !memcmp(c->psk, psk, psk_len) &&
            c->pos_precision == prec)
            return 0;
        if (nucleo_set_channel(n, (uint8_t)idx, name, psk, psk_len) != 0)
            return -1;
        nucleo_set_channel_precision(n, (uint8_t)idx, (uint8_t)prec);
    }
    logf_api(a, "la app cambia el canal %u", (unsigned)idx);
    return 1;
}

/* Un AdminMessage para este nodo. Devuelve el Routing.Error para el ACK (0 = bien). */
static uint8_t handle_admin(mtapi_t *a, const uint8_t *p, size_t len, uint32_t id, int *replied)
{
    nucleo_t *n = a->n;
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    uint8_t b[MTAPI_MAX - 128], in2[64];
    int r = 0;
    while (pb_next(&in, &f)) {
        switch (f.field) {
        case AD_GET_OWNER_REQ: {
            pb_out_t o = {b, b + sizeof(b), 0};
            user_pb(&o, n->my_num, n->long_name, n->short_name, hw_model(n), n->mac, n->role,
                    n->has_keys ? n->pub_key : 0);
            admin_reply(a, id, AD_GET_OWNER_RESP, b, (size_t)(o.p - b));
            *replied = 1;
            break;
        }
        case AD_GET_CONFIG_REQ:
            if (f.wire == 0 && f.v != CONFIG_TYPE_SESSIONKEY) {
                uint32_t v = (uint32_t)f.v + 1;   /* ConfigType -> variante de Config */
                admin_reply(a, id, AD_GET_CONFIG_RESP, b,
                            config_pb(in2, config_inner(n, v, in2, sizeof(in2)), v, b, sizeof(b)));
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
        case AD_GET_CHANNEL_REQ:   /* índice + 1 */
            if (f.wire == 0 && f.v >= 1 && f.v <= NUCLEO_MAX_CHANNELS) {
                admin_reply(a, id, AD_GET_CHANNEL_RESP, b, channel_pb(n, (uint8_t)(f.v - 1), b, sizeof(b)));
                *replied = 1;
            }
            break;
        case AD_GET_METADATA_REQ:
            admin_reply(a, id, AD_GET_METADATA_RESP, b, metadata_pb(n, b, sizeof(b)));
            *replied = 1;
            break;
        case AD_SET_OWNER:
            if (f.wire == 2) r = admin_set_owner(a, f.data, f.len);
            break;
        case AD_SET_CONFIG:
            if (f.wire == 2) r = admin_set_config(a, f.data, f.len);
            break;
        case AD_SET_CHANNEL:
            if (f.wire == 2) r = admin_set_channel(a, f.data, f.len);
            break;
        case AD_SET_MODULE:   /* módulos (MQTT, telemetría...): el nodo no los tiene; se acepta sin hacer nada */
            break;
        case AD_SET_FIXED_POSITION:
            if (f.wire == 2) {
                int32_t lat, lon, alt;
                uint32_t t;
                if (parse_position(f.data, f.len, &lat, &lon, &alt, &t) != 0) {
                    r = -1;
                } else {
                    nucleo_set_position(n, lat, lon, alt, t ? t : unix_now(a), 1);
                    logf_api(a, "posición fija desde la app");
                    r = 1;
                }
            }
            break;
        case AD_REMOVE_FIXED_POSITION:
            if (n->pos.fixed) {
                nucleo_clear_fixed_position(n);
                r = 1;
            }
            break;
        case AD_REMOVE_NODE:
            if (f.wire == 0) nucleo_forget_node(n, (uint32_t)f.v);
            break;
        case AD_NODEDB_RESET:
            for (int i = 0; i < NUCLEO_MAX_NODES; i++)
                if (n->nodes[i].used && n->nodes[i].num != n->my_num)
                    nucleo_forget_node(n, n->nodes[i].num);
            break;
        case AD_BEGIN_EDIT:
            a->editing = 1;
            break;
        case AD_COMMIT_EDIT:
            a->editing = 0;
            if (a->dirty)
                config_changed(a);
            break;
        case AD_REBOOT:
        case AD_SHUTDOWN:   /* no hay nada que reiniciar: los cambios ya se aplican al momento */
            logf_api(a, "la app pide reiniciar o apagar: no hace falta");
            break;
        default:
            break;
        }
        if (r < 0)
            return 32;   /* Routing.Error BAD_REQUEST */
        if (r > 0) {
            config_changed(a);
            r = 0;
        }
    }
    return in.err ? 32 : 0;
}

/* ------------------------------------------------------------------ paquetes de la app (MeshService::handleToRadio) */
static void handle_packet(mtapi_t *a, const uint8_t *p, size_t len)
{
    nucleo_t *n = a->n;
    pb_in_t in = {p, p + len, 0};
    pb_field_t f;
    uint32_t to = 0, id = 0, ch = 0, hop_limit = 0;
    uint8_t want_ack = 0, encrypted = 0, pki = 0;
    const uint8_t *data = 0;
    size_t dlen = 0;
    while (pb_next(&in, &f)) {
        switch (f.field) {
        case 2: if (f.wire == 5) to = (uint32_t)f.v; break;
        case 3: if (f.wire == 0) ch = (uint32_t)f.v; break;
        case 4: if (f.wire == 2) { data = f.data; dlen = f.len; } break;
        case 5: encrypted = 1; break;
        case 6: if (f.wire == 5) id = (uint32_t)f.v; break;
        case 9: if (f.wire == 0) hop_limit = (uint32_t)f.v; break;
        case 10: if (f.wire == 0) want_ack = f.v != 0; break;
        case 17: if (f.wire == 0) pki = f.v != 0; break;
        default: break;
        }
    }
    if (in.err || encrypted || !data) {   /* modo transparente (paquetes ya cifrados): no se admite */
        send_queue_status(a, 1, id);
        return;
    }
    if (to == n->my_num || to == 0) {
        /* Para este mismo nodo: administración (AdminMessage). Lo demás se acepta y no se hace nada. */
        send_queue_status(a, 0, id);
        pb_in_t din = {data, data + dlen, 0};
        pb_field_t g;
        uint32_t port = 0;
        uint8_t want_response = 0;
        const uint8_t *payload = 0;
        size_t plen = 0;
        while (pb_next(&din, &g)) {
            if (g.field == 1 && g.wire == 0) port = (uint32_t)g.v;
            else if (g.field == 2 && g.wire == 2) { payload = g.data; plen = g.len; }
            else if (g.field == 3 && g.wire == 0) want_response = g.v != 0;
        }
        if (!din.err && port == PORT_POSITION && payload) {
            /* El GPS del móvil (la app lo manda a su propio nodo): es la posición del nodo, salvo si hay una fija */
            int32_t lat, lon, alt;
            uint32_t t;
            if (parse_position(payload, plen, &lat, &lon, &alt, &t) == 0)
                nucleo_set_position(n, lat, lon, alt, t ? t : unix_now(a), 0);
            return;
        }
        if (din.err || port != PORT_ADMIN)
            return;
        int replied = 0;
        uint8_t err = handle_admin(a, payload ? payload : (const uint8_t *)"", plen, id, &replied);
        /* ReliableRouter: un paquete para nosotros con want_ack se confirma; los "set" con want_response, con un
         * Routing vacío (AdminModule: allocErrorResponse). Los "get" ya llevan su respuesta. */
        if (id && !replied && (want_ack || want_response || err))
            send_local_routing(a, id, err, 0);
        return;
    }
    /* La app manda los directos cifrados con clave pública en su "canal" 8 (PKC_CHANNEL_INDEX) con pki_encrypted;
     * el núcleo decide solo cuándo se usa PKI, así que se mandan por el canal 0. */
    if (pki || ch == 8)
        ch = 0;
    uint8_t err = 0;
    uint32_t sent = nucleo_send_data(n, to, (uint8_t)(ch < NUCLEO_MAX_CHANNELS ? ch : 0xFF), data, dlen, id, want_ack,
                                     (uint8_t)hop_limit, &err);
    send_queue_status(a, sent ? 0 : err, sent ? sent : id);
    if (!sent && id)   /* Router::abortSendAndNak: la app se entera del fallo */
        send_local_routing(a, id, err ? err : NUCLEO_ERR_NO_INTERFACE, (uint8_t)ch);
}

void mtapi_init(mtapi_t *a, nucleo_t *n, void (*send)(void *, const uint8_t *, size_t), uint32_t (*unix_time)(void *),
                void *user)
{
    memset(a, 0, sizeof(*a));
    a->n = n;
    a->send = send;
    a->unix_time = unix_time;
    a->user = user;
}

void mtapi_on_config_change(mtapi_t *a, void (*changed)(void *user)) { a->changed = changed; }

static void logf_api(mtapi_t *a, const char *fmt, ...)
{
    nucleo_t *n = a->n;
    if (!n->io.event)
        return;
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    nucleo_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = NUCLEO_EV_LOG;
    ev.u.text = buf;
    n->io.event(n->io.user, &ev);
}

void mtapi_toradio(mtapi_t *a, const uint8_t *msg, size_t len)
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
            /* Heartbeat { nonce = 1 }: nonce 1 pide difundir nuestra NodeInfo; siempre se contesta con QueueStatus */
            pb_in_t h = {f.data, f.data + f.len, 0};
            pb_field_t g;
            while (pb_next(&h, &g))
                if (g.field == 1 && g.wire == 0 && g.v == 1)
                    nucleo_send_nodeinfo(a->n, NUCLEO_BROADCAST, 0);
            send_queue_status(a, 0, 0);
        }
    }
}

void mtapi_event(mtapi_t *a, const nucleo_event_t *ev)
{
    if (!a->ready)
        return;
    nucleo_t *n = a->n;
    if (ev->type == NUCLEO_EV_PACKET) {
        const nucleo_pkt_t *k = &ev->pkt;
        /* Como el firmware: al teléfono sólo lo descifrado que es para nosotros o para todos */
        if (k->channel == 0xFF || !k->data || k->from == n->my_num ||
            (k->to != n->my_num && k->to != NUCLEO_BROADCAST))
            return;
        pkt_app_t p;
        memset(&p, 0, sizeof(p));
        p.from = k->from;
        p.to = k->to;
        p.id = k->id;
        p.channel = k->channel;
        p.hop_limit = k->hop_limit;
        p.hop_start = k->hop_start;
        p.want_ack = k->want_ack;
        p.next_hop = k->next_hop;
        p.relay = k->relay_node;
        p.rssi = k->rssi;
        p.snr = k->snr;
        p.has_rx = 1;
        p.rx_time = unix_now(a);
        p.data = k->data;
        p.data_len = k->data_len;
        if (k->pki) {
            const nucleo_node_t *nd = nucleo_node(n, k->from);
            p.pki = 1;
            p.public_key = nd && nd->has_key ? nd->public_key : 0;
        }
        send_packet(a, &p);
    } else if (ev->type == NUCLEO_EV_ACK && ev->u.ack.local) {
        send_local_routing(a, ev->u.ack.request_id, ev->u.ack.error, ev->u.ack.channel);
    }
}

void mtapi_replay(mtapi_t *a, uint32_t from, uint32_t to, uint32_t id, uint8_t channel, uint8_t pki, uint32_t rx_time,
                  int16_t rssi, float snr, uint8_t hop_start, uint8_t hop_limit, const uint8_t *data, size_t len)
{
    if (!a->ready)
        return;
    pkt_app_t p;
    memset(&p, 0, sizeof(p));
    p.from = from;
    p.to = to;
    p.id = id;
    p.channel = channel;
    p.rx_time = rx_time;
    p.rssi = rssi;
    p.snr = snr;
    p.has_rx = rssi != 0;
    p.hop_start = hop_start;
    p.hop_limit = hop_limit;
    p.data = data;
    p.data_len = len;
    if (pki) {
        const nucleo_node_t *nd = nucleo_node(a->n, from);
        p.pki = 1;
        p.public_key = nd && nd->has_key ? nd->public_key : 0;
    }
    send_packet(a, &p);
}

void mtapi_routing(mtapi_t *a, uint32_t from, uint32_t request_id, uint8_t error, uint8_t channel)
{
    if (!a->ready)
        return;
    uint8_t routing[2] = {0x18, error};
    uint8_t d[24];
    pb_out_t o = {d, d + sizeof(d), 0};
    pb_varint(&o, 1, PORT_ROUTING);
    pb_bytes(&o, 2, routing, 2);
    pb_fixed32(&o, 6, request_id);
    pkt_app_t p;
    memset(&p, 0, sizeof(p));
    p.from = from;
    p.to = a->n->my_num;
    p.id = a->n->io.random32(a->n->io.user);
    p.rx_time = unix_now(a);
    p.channel = channel;
    p.data = d;
    p.data_len = (size_t)(o.p - d);
    send_packet(a, &p);
}

/* ------------------------------------------------------------------ marco de StreamAPI */
#define START1 0x94
#define START2 0xC3

void mtapi_stream_init(mtapi_stream_t *s) { memset(s, 0, sizeof(*s)); }

int mtapi_stream_push(mtapi_stream_t *s, uint8_t b, const uint8_t **msg, size_t *len)
{
    switch (s->st) {
    case 0:
        if (b == START1) s->st = 1;
        return 0;
    case 1:
        s->st = b == START2 ? 2 : (b == START1 ? 1 : 0);   /* 0x94 0x94 0xC3: el segundo 0x94 empieza el marco */
        return 0;
    case 2:
        s->need = (uint16_t)(b << 8);
        s->st = 3;
        return 0;
    case 3:
        s->need |= b;
        s->n = 0;
        if (s->need == 0 || s->need > MTAPI_MAX) {   /* longitud imposible: se busca el siguiente marco */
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

size_t mtapi_stream_frame(const uint8_t *msg, size_t len, uint8_t *out)
{
    out[0] = START1;
    out[1] = START2;
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    memcpy(out + 4, msg, len);
    return len + 4;
}
