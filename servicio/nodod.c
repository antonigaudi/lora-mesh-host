/* nodod: servicio del nodo LoRa para Linux (PC o Raspberry Pi). GPL-3.0-or-later.
 * Es el ÚNICO que abre el puerto serie del módem y lleva el núcleo; las apps se conectan a un socket Unix y hablan
 * con líneas JSON. Varias apps a la vez sin conflicto: cada una recibe sus respuestas y todas reciben los eventos.
 * Ver ../docs/SERVICIO.md para el protocolo de las apps.
 *
 *   nodod [-d /dev/ttyUSB0 | -d tcp://host:puerto] [-s socket] [-n "Nombre largo"] [-c CORTO] [-p longfast] [-r eu868] [-R client] [-P 20]
 *         [-k base64_psk] [-C nombre_canal] [-v]
 */
#define _GNU_SOURCE   /* accept4, cfmakeraw */
#include "nucleo.h"
#include "api_mt.h"
#include "almacen.h"
#include "toque.h"
#include "pb.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 16
#define CLIENT_IN 2048
#define CLIENT_OUT 65536

typedef struct {
    int fd;
    char in[CLIENT_IN];
    size_t in_n;
    char out[CLIENT_OUT];
    size_t out_n;
    int want_packets;      /* el evento "packet" (todo lo que se oye) sólo a quien lo pide */
    int mt;                /* 1 = app de Meshtastic (API de cliente por TCP); 0 = app con JSON */
    mtapi_t api;
    mtapi_stream_t st;
    uint32_t replay_seq;   /* app de Meshtastic: hasta dónde se le ha dado lo guardado (0 = aún no empezado) */
    int replay_done;
} client_t;

static client_t clients[MAX_CLIENTS];
static int serial_fd = -1, listen_fd = -1, mt_fd = -1, verbose = 0;
static volatile sig_atomic_t stop = 0;
static nucleo_t nuc;
/* Almacén (opción -D, sólo en los nodos elegidos: repetidor, refugio): historial que se entrega a quien se conecta y
 * directos propios pendientes. Nada de lo guardado se vuelve a difundir por la radio. */
static almacen_t alm;
static int alm_on = 0;
static alm_out_t *resend_entry;   /* reintento en curso: el evento SENT de ese envío no es un mensaje nuevo */
#define PORT_WAYPOINT 8
#define PORT_PRIVATE 256
#define OUT_RETRY_S 30           /* entre reintentos de un directo pendiente */
#define OUT_IMPLICIT_S 600       /* tras un ACK implícito (lo repitió un vecino) se espera más antes de reintentar */
#define OUT_EXPIRE_S (7 * 86400)
#define OUT_MAX_TRIES 8
static const char *sock_path;
static const char *config_path;   /* -S: configuración que se cambia desde la app (0 = no se guarda) */

/* ------------------------------------------------------------------ E/S del núcleo */
static void io_write(void *u, const uint8_t *b, size_t n)
{
    (void)u;
    while (n) {
        ssize_t w = write(serial_fd, b, n);
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            fprintf(stderr, "nodod: error escribiendo al módem: %s\n", strerror(errno));
            return;
        }
        b += w;
        n -= (size_t)w;
    }
}
static uint32_t io_now(void *u)
{
    (void)u;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000);
}
static uint32_t io_rand(void *u)
{
    (void)u;
    uint32_t r = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, &r, sizeof(r)) != (ssize_t)sizeof(r))
            r = (uint32_t)time(0);
        close(fd);
    }
    return r;
}

/* ------------------------------------------------------------------ JSON mínimo */
typedef struct { char *p; size_t n, cap; } sb_t;
static void sb_add(sb_t *s, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(s->p + s->n, s->cap - s->n, fmt, ap);
    va_end(ap);
    if (k > 0)
        s->n = s->n + (size_t)k < s->cap ? s->n + (size_t)k : s->cap - 1;
}
static void sb_str(sb_t *s, const char *t)   /* cadena JSON con escapes */
{
    sb_add(s, "\"");
    for (; *t; t++) {
        unsigned char c = (unsigned char)*t;
        if (c == '"' || c == '\\') sb_add(s, "\\%c", c);
        else if (c == '\n') sb_add(s, "\\n");
        else if (c < 0x20) sb_add(s, "\\u%04x", c);
        else sb_add(s, "%c", c);
    }
    sb_add(s, "\"");
}

/* Busca "clave": en un objeto plano. Devuelve el puntero al valor o 0. */
static const char *json_find(const char *j, const char *key)
{
    size_t kl = strlen(key);
    for (const char *p = j; (p = strchr(p, '"')); p++) {
        if (!strncmp(p + 1, key, kl) && p[1 + kl] == '"') {
            const char *v = p + 2 + kl;
            while (*v == ' ' || *v == '\t') v++;
            if (*v != ':')
                continue;
            v++;
            while (*v == ' ' || *v == '\t') v++;
            return v;
        }
        /* saltar el resto de esta cadena */
        for (p++; *p && *p != '"'; p++)
            if (*p == '\\' && p[1]) p++;
        if (!*p) break;
    }
    return 0;
}
static int json_str(const char *j, const char *key, char *out, size_t cap)
{
    const char *v = json_find(j, key);
    size_t o = 0;
    if (!v || *v != '"')
        return 0;
    for (v++; *v && *v != '"' && o + 1 < cap; v++) {
        if (*v == '\\' && v[1]) {
            v++;
            if (*v == 'n') out[o++] = '\n';
            else if (*v == 't') out[o++] = '\t';
            else if (*v == 'u') {   /* \uXXXX -> UTF-8 (sin pares sustitutos) */
                unsigned cp = 0;
                for (int i = 1; i <= 4; i++)   /* cuatro cifras justas: no leer más allá del final */
                    if (!isxdigit((unsigned char)v[i])) return 0;
                if (sscanf(v + 1, "%4x", &cp) != 1 || cp == 0) return 0;
                v += 4;
                if (cp < 0x80) out[o++] = (char)cp;
                else if (cp < 0x800 && o + 2 < cap) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
                else if (o + 3 < cap) { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
            } else out[o++] = *v;
        } else {
            out[o++] = *v;
        }
    }
    out[o] = 0;
    return 1;
}
static int json_num(const char *j, const char *key, double *d)
{
    const char *v = json_find(j, key);
    char *e;
    if (!v)
        return 0;
    *d = strtod(v, &e);
    return e != v;
}
/* Números de las órdenes: si viene la clave pero el valor no cabe (negativo, enorme, NaN), se marca num_bad
 * y la orden se rechaza; convertir así un double a entero sería comportamiento indefinido. */
static int num_bad;
static uint32_t json_u(const char *j, const char *key, uint32_t def, uint32_t max)
{
    double d;
    if (!json_num(j, key, &d))
        return def;
    if (!(d >= 0 && d <= (double)max)) {
        num_bad = 1;
        return def;
    }
    return (uint32_t)d;
}
static int json_pos(const char *j, double *lat, double *lon)
{
    if (!json_num(j, "lat", lat) || !json_num(j, "lon", lon))
        return 0;
    if (!(*lat >= -90 && *lat <= 90 && *lon >= -180 && *lon <= 180)) {
        num_bad = 1;
        return 0;
    }
    return 1;
}
static int json_bool(const char *j, const char *key)
{
    const char *v = json_find(j, key);
    return v && !strncmp(v, "true", 4);
}

/* ------------------------------------------------------------------ clientes */
static void client_close(client_t *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        if (verbose) fprintf(stderr, "nodod: app desconectada\n");
    }
    c->fd = -1;
}
static void client_send(client_t *c, const char *line, size_t n)
{
    if (c->fd < 0)
        return;
    if (c->out_n + n + 1 > CLIENT_OUT) {     /* app que no lee: se la desconecta para no frenar a las demás */
        fprintf(stderr, "nodod: app lenta, desconectada\n");
        client_close(c);
        return;
    }
    memcpy(c->out + c->out_n, line, n);
    c->out_n += n;
    c->out[c->out_n++] = '\n';
}
/* Un FromRadio para una app de Meshtastic, con el marco de StreamAPI */
static void mt_send(void *user, const uint8_t *msg, size_t len)
{
    client_t *c = user;
    if (c->fd < 0)
        return;
    if (c->out_n + len + 4 > CLIENT_OUT) {
        fprintf(stderr, "nodod: app de Meshtastic lenta, desconectada\n");
        client_close(c);
        return;
    }
    c->out_n += mtapi_stream_frame(msg, len, (uint8_t *)c->out + c->out_n);
}
static uint32_t unix_time(void *user)
{
    (void)user;
    return (uint32_t)time(0);
}
static void broadcast(const char *line, size_t n, int is_packet)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && !clients[i].mt && (!is_packet || clients[i].want_packets))
            client_send(&clients[i], line, n);
}

static void num_id(uint32_t num, char out[12]) { snprintf(out, 12, "!%08x", (unsigned)num); }

static void b64enc(const uint8_t *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}

static void pkt_json(sb_t *s, const nucleo_pkt_t *p)
{
    char f[12], t[12];
    num_id(p->from, f);
    if (p->to == NUCLEO_BROADCAST) strcpy(t, "^all"); else num_id(p->to, t);
    sb_add(s, "\"from\":\"%s\",\"to\":\"%s\",\"id\":%u,\"rssi\":%d,\"snr\":%.2f,\"hop_limit\":%u,\"hop_start\":%u",
           f, t, (unsigned)p->id, p->rssi, p->snr, p->hop_limit, p->hop_start);
    if (p->channel != 0xFF) sb_add(s, ",\"channel\":%u,\"portnum\":%u", p->channel, p->portnum);
    else sb_add(s, ",\"channel\":null,\"encrypted\":true");
    if (p->pki) sb_add(s, ",\"pki\":true");
}

static void sb_str(sb_t *s, const char *t);
/* ,"toque":{...},"text":"..." de una carga de PRIVATE_APP si es un mensaje de un toque */
static void toque_json(sb_t *s, const uint8_t *p, size_t len)
{
    toque_t t;
    if (!toque_decodificar(p, len, &t))
        return;
    char txt[160];
    sb_add(s, ",\"toque\":{\"codigo\":%u,\"version\":%u,\"conocido\":%s", t.codigo, t.version,
           toque_conocido(&t) ? "true" : "false");
    if (t.has & TQ_PUESTO) sb_add(s, ",\"puesto\":%u", (unsigned)t.puesto);
    if (t.has & TQ_ESPECIE) sb_add(s, ",\"especie\":%u", (unsigned)t.especie);
    if (t.has & TQ_CANTIDAD) sb_add(s, ",\"cantidad\":%u", (unsigned)t.cantidad);
    if (t.has & TQ_PERRO) sb_add(s, ",\"perro\":%u", (unsigned)t.perro);
    if (t.has & TQ_CONTESTA) sb_add(s, ",\"contesta\":%u", (unsigned)t.contesta);
    if (t.has & TQ_SEXO) sb_add(s, ",\"sexo\":%u", (unsigned)t.sexo);
    if (t.has & TQ_MODALIDAD) sb_add(s, ",\"modalidad\":%u", (unsigned)t.modalidad);
    if (t.has & TQ_POS) sb_add(s, ",\"lat\":%.5f,\"lon\":%.5f", t.lat_e5 / 1e5, t.lon_e5 / 1e5);
    sb_add(s, "},\"text\":");
    toque_texto(&t, txt, sizeof(txt));
    sb_str(s, txt);
}

/* Data.reply_id (campo 7) */
static uint32_t data_reply_id(const uint8_t *d, size_t len)
{
    pb_in_t in = {d, d + len, 0};
    pb_field_t f;
    while (pb_next(&in, &f))
        if (f.field == 7 && f.wire == 5)
            return (uint32_t)f.v;
    return 0;
}

static int storable(uint16_t port) { return port == PORT_TEXT || port == PORT_WAYPOINT || port == PORT_PRIVATE; }
static int for_apps(uint32_t from, uint32_t to)
{
    return from != nuc.my_num && (to == NUCLEO_BROADCAST || to == nuc.my_num);
}
static int mt_ready(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].mt && clients[i].api.ready)
            return 1;
    return 0;
}
static void broadcast(const char *line, size_t n, int is_packet);

static void out_event(const char *what, const alm_out_t *o, uint8_t error)
{
    char b[256], t[12];
    num_id(o->to, t);
    int k = snprintf(b, sizeof(b), "{\"event\":\"%s\",\"id\":%u,\"to\":\"%s\",\"tries\":%u,\"error\":%u}", what,
                     (unsigned)o->orig_id, t, o->tries, error);
    broadcast(b, (size_t)k, 0);
}

/* Reintenta un directo pendiente para "to" (se acaba de oír a ese nodo). Uno cada vez. */
static void outbox_try(uint32_t to)
{
    uint32_t t = (uint32_t)time(0);
    for (int i = 0; i < ALM_OUTBOX; i++) {
        alm_out_t *o = &alm.out[i];
        if (!o->used || o->to != to || o->in_flight || t < o->t_last + OUT_RETRY_S)
            continue;
        uint8_t err = 0;
        resend_entry = o;
        uint32_t id = nucleo_send_data(&nuc, o->to, o->ch, o->data, o->len, 0, 1, 0, &err);
        resend_entry = 0;
        if (id && verbose)
            fprintf(stderr, "nodod: reintento del directo %08x a !%08x (id nuevo %08x)\n", (unsigned)o->orig_id,
                    (unsigned)to, (unsigned)id);
        return;
    }
}

static void outbox_tick(void)
{
    uint32_t t = (uint32_t)time(0);
    for (int i = 0; i < ALM_OUTBOX; i++) {
        alm_out_t *o = &alm.out[i];
        if (!o->used || o->in_flight)
            continue;
        if (t > o->t_created + OUT_EXPIRE_S || o->tries >= OUT_MAX_TRIES) {
            out_event("outbox_expired", o, NUCLEO_ERR_MAX_RETRANSMIT);
            alm_out_del(&alm, o);
            continue;
        }
        /* se le oyó cuando aún no tocaba reintentar: se reintenta ahora */
        const nucleo_node_t *nd = nucleo_node(&nuc, o->to);
        if (nd && t >= o->t_last + OUT_RETRY_S) {
            uint32_t hace = (io_now(0) - nd->last_heard_ms) / 1000;
            if (t - hace > o->t_last)
                outbox_try(o->to);
        }
    }
}

static void store_event(const nucleo_event_t *ev)
{
    const nucleo_pkt_t *k = &ev->pkt;
    uint32_t now_s = (uint32_t)time(0);
    switch (ev->type) {
    case NUCLEO_EV_PACKET:
        if (k->from != nuc.my_num)
            outbox_try(k->from);
        if (k->channel != 0xFF && k->data && storable(k->portnum)) {
            alm_msg_t m;
            memset(&m, 0, sizeof(m));
            m.t = now_s; m.from = k->from; m.to = k->to; m.id = k->id; m.port = k->portnum; m.ch = k->channel;
            m.pki = k->pki; m.hop_start = k->hop_start; m.hop_limit = k->hop_limit; m.rssi = k->rssi; m.snr = k->snr;
            m.len = (uint8_t)(k->data_len < ALM_DATA ? k->data_len : ALM_DATA);
            memcpy(m.data, k->data, m.len);
            const alm_msg_t *g = alm_add(&alm, &m);
            if (for_apps(k->from, k->to) && mt_ready())   /* se le entrega ahora mismo: ya no está pendiente */
                alm_set_app_seq(&alm, g->seq);
        }
        break;
    case NUCLEO_EV_NODEINFO:
        if (!ev->u.node.key_mismatch)
            outbox_try(k->from);
        break;
    case NUCLEO_EV_SENT:
        if (resend_entry) {
            if (!ev->u.sent.err) {
                resend_entry->cur_id = k->id;
                resend_entry->in_flight = 1;
                resend_entry->t_last = now_s;
                resend_entry->tries++;
                alm_out_save(&alm);
            }
            break;
        }
        if (!ev->u.sent.err && storable(k->portnum) && k->data) {
            alm_msg_t m;
            memset(&m, 0, sizeof(m));
            m.t = now_s; m.tx = 1; m.from = k->from; m.to = k->to; m.id = k->id; m.port = k->portnum;
            m.ch = k->channel; m.pki = k->pki; m.hop_start = k->hop_start; m.hop_limit = k->hop_limit;
            m.len = (uint8_t)(k->data_len < ALM_DATA ? k->data_len : ALM_DATA);
            memcpy(m.data, k->data, m.len);
            alm_add(&alm, &m);
        }
        /* directos propios con confirmación: se guardan hasta que llegue el ACK del destinatario */
        if (k->to != NUCLEO_BROADCAST && k->to != nuc.my_num && k->want_ack && storable(k->portnum) && k->id &&
            (!ev->u.sent.err || ev->u.sent.err == NUCLEO_ERR_PKI_SEND_FAIL_PUBLIC_KEY)) {
            alm_out_t *o = alm_out_add(&alm, k->to, k->id, k->channel, k->data, k->data_len, now_s);
            if (o && !ev->u.sent.err)
                o->in_flight = 1;
            else if (o) {   /* sin su clave: se le pide la NodeInfo y se manda cuando llegue */
                o->t_last = 0;
                nucleo_send_nodeinfo(&nuc, k->to, 1);
            }
        }
        break;
    case NUCLEO_EV_ACK: {
        alm_out_t *o = alm_out_by_id(&alm, ev->u.ack.request_id);
        if (!o)
            break;
        uint8_t e = ev->u.ack.error;
        if (!e && !ev->u.ack.local) {           /* confirmado por el destinatario */
            if (o->cur_id != o->orig_id) {      /* tarde y con otro id: se avisa por el id que conoce la app */
                out_event("ack", o, 0);
                for (int i = 0; i < MAX_CLIENTS; i++)
                    if (clients[i].fd >= 0 && clients[i].mt)
                        mtapi_routing(&clients[i].api, o->to, o->orig_id, 0, o->ch);
            }
            alm_out_del(&alm, o);
        } else if (!e) {                        /* ACK implícito: un vecino lo ha repetido, puede haber llegado */
            o->in_flight = 0;
            o->t_last = now_s + OUT_IMPLICIT_S - OUT_RETRY_S;
            alm_out_save(&alm);
        } else if (e == NUCLEO_ERR_MAX_RETRANSMIT || e == NUCLEO_ERR_PKI_UNKNOWN_PUBKEY ||
                   e == NUCLEO_ERR_PKI_SEND_FAIL_PUBLIC_KEY) {
            o->in_flight = 0;
            o->t_last = now_s;
            alm_out_save(&alm);
            if (e == NUCLEO_ERR_PKI_UNKNOWN_PUBKEY)   /* no tiene nuestra clave: se la mandamos */
                nucleo_send_nodeinfo(&nuc, o->to, 0);
        } else {                                /* error definitivo (canal, tamaño...) */
            out_event("outbox_dropped", o, e);
            alm_out_del(&alm, o);
        }
        break;
    }
    default:
        break;
    }
}

/* App de Meshtastic recién configurada: se le da lo que llegó mientras no había ninguna conectada (por tandas, para
 * no llenar su búfer). */
static void replay_step(client_t *c)
{
    if (!alm_on || !c->mt || !c->api.ready || c->replay_done)
        return;
    if (!c->replay_seq)
        c->replay_seq = alm.app_seq ? alm.app_seq : 0;
    size_t n = alm_count(&alm);
    for (size_t i = 0; i < n && c->out_n < CLIENT_OUT / 2; i++) {
        const alm_msg_t *m = alm_get(&alm, i);
        if (m->seq <= c->replay_seq)
            continue;
        c->replay_seq = m->seq;
        if (m->tx || !for_apps(m->from, m->to))
            continue;
        mtapi_replay(&c->api, m->from, m->to, m->id, m->ch, m->pki, m->t, m->rssi, m->snr, m->hop_start, m->hop_limit,
                     m->data, m->len);
    }
    if (c->out_n < CLIENT_OUT / 2) {   /* terminado */
        c->replay_done = 1;
        if (n && alm_get(&alm, n - 1)->seq > alm.app_seq)
            alm_set_app_seq(&alm, alm_get(&alm, n - 1)->seq);
    }
}

static void io_event(void *u, const nucleo_event_t *ev)
{
    (void)u;
    if (alm_on)
        store_event(ev);
    if (ev->type == NUCLEO_EV_SENT)
        return;
    char buf[1024];
    sb_t s = {buf, 0, sizeof(buf)};
    int is_packet = 0;
    char id[12];
    switch (ev->type) {
    case NUCLEO_EV_READY:
        num_id(ev->u.ready.my_num, id);
        sb_add(&s, "{\"event\":\"ready\",\"node\":\"%s\",\"num\":%u,\"freq_hz\":%u,\"power_dbm\":%d,\"slot_ms\":%u,\"preset\":",
               id, (unsigned)ev->u.ready.my_num, (unsigned)ev->u.ready.freq_hz, ev->u.ready.power, ev->u.ready.slot_ms);
        sb_str(&s, nucleo_preset_name(nuc.preset));
        sb_add(&s, "}");
        fprintf(stderr, "nodod: listo, nodo %s en %.3f MHz, %d dBm\n", id, ev->u.ready.freq_hz / 1e6, ev->u.ready.power);
        break;
    case NUCLEO_EV_MODEM_ERROR:
        sb_add(&s, "{\"event\":\"modem_error\",\"error\":");
        sb_str(&s, ev->u.text);
        sb_add(&s, "}");
        fprintf(stderr, "nodod: el módem rechaza la configuración: %s\n", ev->u.text);
        break;
    case NUCLEO_EV_TEXT:
        sb_add(&s, "{\"event\":\"text\",");
        pkt_json(&s, &ev->pkt);
        sb_add(&s, ",\"text\":");
        sb_str(&s, ev->u.text);
        sb_add(&s, "}");
        break;
    case NUCLEO_EV_NODEINFO:
        sb_add(&s, "{\"event\":\"nodeinfo\",");
        pkt_json(&s, &ev->pkt);
        sb_add(&s, ",\"user_id\":");
        sb_str(&s, ev->u.node.id);
        sb_add(&s, ",\"long_name\":");
        sb_str(&s, ev->u.node.long_name);
        sb_add(&s, ",\"short_name\":");
        sb_str(&s, ev->u.node.short_name);
        sb_add(&s, ",\"hw_model\":%u", ev->u.node.hw_model);
        if (ev->u.node.has_key) {
            char k[48];
            b64enc(ev->u.node.public_key, 32, k);
            sb_add(&s, ",\"public_key\":\"%s\"", k);
        }
        if (ev->u.node.key_mismatch)
            sb_add(&s, ",\"key_mismatch\":true");
        sb_add(&s, "}");
        break;
    case NUCLEO_EV_POSITION:
        sb_add(&s, "{\"event\":\"position\",");
        pkt_json(&s, &ev->pkt);
        if (ev->u.pos.has_latlon)
            sb_add(&s, ",\"lat\":%.7f,\"lon\":%.7f", ev->u.pos.lat_i / 1e7, ev->u.pos.lon_i / 1e7);
        sb_add(&s, ",\"alt\":%d,\"time\":%u}", (int)ev->u.pos.alt, (unsigned)ev->u.pos.time);
        break;
    case NUCLEO_EV_PACKET:
        is_packet = 1;
        sb_add(&s, "{\"event\":\"packet\",");
        pkt_json(&s, &ev->pkt);
        sb_add(&s, "}");
        if (ev->pkt.portnum == TOQUE_PORT && ev->pkt.payload && ev->pkt.from != nuc.my_num) {
            /* mensaje de un toque: evento propio para todas las apps */
            char b2[640];
            sb_t s2 = {b2, 0, sizeof(b2)};
            toque_t t;
            if (toque_decodificar(ev->pkt.payload, ev->pkt.len, &t)) {
                sb_add(&s2, "{\"event\":\"toque\",");
                pkt_json(&s2, &ev->pkt);
                uint32_t rid = ev->pkt.data ? data_reply_id(ev->pkt.data, ev->pkt.data_len) : 0;
                if (rid) sb_add(&s2, ",\"reply_id\":%u", (unsigned)rid);
                toque_json(&s2, ev->pkt.payload, ev->pkt.len);
                sb_add(&s2, "}");
                broadcast(b2, s2.n, 0);
            }
        }
        break;
    case NUCLEO_EV_TX_RESULT: {
        static const char *st[] = {"sent", "duty_cycle", "too_long", "not_configured", "busy", "cancelled", "queue_full", "radio_error"};
        sb_add(&s, "{\"event\":\"tx_result\",\"id\":%u,\"status\":\"%s\",\"airtime_ms\":%u}", (unsigned)ev->u.tx.id,
               ev->u.tx.status < 8 ? st[ev->u.tx.status] : "?", ev->u.tx.toa_ms);
        break;
    }
    case NUCLEO_EV_STATUS: {
        const mp_status_t *m = &ev->u.status;
        sb_add(&s, "{\"event\":\"status\",\"uptime_s\":%u,\"airtime_hour_ms\":%u,\"airtime_limit_hour_ms\":%u,"
                   "\"rx_ok\":%u,\"rx_crc_err\":%u,\"tx_ok\":%u,\"queue\":%u,\"batt_mv\":%u,\"channel_util\":%.1f}",
               (unsigned)m->uptime_s, (unsigned)m->tx_air_hour_ms, (unsigned)m->tx_limit_hour_ms, (unsigned)m->rx_ok,
               (unsigned)m->rx_crc_err, (unsigned)m->tx_ok, m->queue, m->batt_mv, nucleo_channel_util(&nuc));
        break;
    }
    case NUCLEO_EV_ACK: {
        char f[12];
        num_id(ev->u.ack.from, f);
        sb_add(&s, "{\"event\":\"ack\",\"id\":%u,\"from\":\"%s\",\"error\":%u,\"implicit\":%s}",
               (unsigned)ev->u.ack.request_id, f, ev->u.ack.error,
               ev->u.ack.local && !ev->u.ack.error ? "true" : "false");
        break;
    }
    case NUCLEO_EV_SENT:
        break;
    case NUCLEO_EV_LOG:
        if (verbose) fprintf(stderr, "nodod: %s\n", ev->u.text);
        sb_add(&s, "{\"event\":\"log\",\"text\":");
        sb_str(&s, ev->u.text);
        sb_add(&s, "}");
        break;
    }
    if (s.n)
        broadcast(buf, s.n, is_packet);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].mt)
            mtapi_event(&clients[i].api, ev);
}

/* to: "^all" / "broadcast" / "!c4aabbcc" / número */
static int parse_dest(const char *line, uint32_t *to)
{
    char t[24];
    double d;
    *to = NUCLEO_BROADCAST;
    if (json_str(line, "to", t, sizeof(t))) {
        if (!strcmp(t, "^all") || !strcmp(t, "broadcast"))
            return 1;
        if (t[0] == '!') {
            char *e;
            unsigned long v = strtoul(t + 1, &e, 16);
            if (*e || e == t + 1) return 0;
            *to = (uint32_t)v;
            return 1;
        }
        return 0;
    }
    if (json_num(line, "to", &d)) {
        if (!(d >= 0 && d <= 0xFFFFFFFFu))
            return 0;
        *to = (uint32_t)d;
        return 1;
    }
    return 1;
}

/* history {since: seq, limit: 50, peer: "!x"} · outbox · outbox_del {id} : respuestas que pueden ser largas */
static void store_cmd(client_t *c, const char *cmd, const char *line, const char *req)
{
    static char out[CLIENT_OUT / 2];
    sb_t s = {out, 0, sizeof(out)};
    double d;
    sb_add(&s, "{\"req\":");
    sb_str(&s, req);
    if (!strcmp(cmd, "outbox_del")) {
        int ok = 0;
        if (json_num(line, "id", &d) && d >= 0 && d <= 0xFFFFFFFFu)
            for (int i = 0; i < ALM_OUTBOX; i++)
                if (alm.out[i].used && alm.out[i].orig_id == (uint32_t)d && !alm.out[i].in_flight) {
                    alm_out_del(&alm, &alm.out[i]);
                    ok = 1;
                }
        sb_add(&s, ok ? ",\"ok\":true}" : ",\"ok\":false,\"error\":\"no está (o se está enviando ahora)\"}");
    } else if (!strcmp(cmd, "outbox")) {
        sb_add(&s, ",\"ok\":true,\"outbox\":[");
        int first = 1;
        for (int i = 0; i < ALM_OUTBOX; i++) {
            const alm_out_t *o = &alm.out[i];
            if (!o->used)
                continue;
            char t[12];
            num_id(o->to, t);
            sb_add(&s, "%s{\"id\":%u,\"to\":\"%s\",\"t\":%u,\"tries\":%u,\"sending\":%s}", first ? "" : ",",
                   (unsigned)o->orig_id, t, (unsigned)o->t_created, o->tries, o->in_flight ? "true" : "false");
            first = 0;
        }
        sb_add(&s, "]}");
    } else {
        uint32_t since = json_u(line, "since", 0, 0xFFFFFFFFu), peer = 0;
        int limit = (int)json_u(line, "limit", 50, 500);
        if (limit < 1) limit = 1;
        if (limit > 500) limit = 500;
        char ps[16];
        if (json_str(line, "peer", ps, sizeof(ps)))
            peer = (uint32_t)strtoul(ps[0] == '!' ? ps + 1 : ps, 0, 16);
        /* los últimos "limit" que cumplen, en orden */
        size_t n = alm_count(&alm), start = n;
        int k = 0;
        while (start > 0 && k < limit) {
            const alm_msg_t *m = alm_get(&alm, start - 1);
            if (m->seq <= since)
                break;
            if (!peer || m->from == peer || m->to == peer)
                k++;
            start--;
        }
        sb_add(&s, ",\"ok\":true,\"messages\":[");
        int first = 1;
        for (size_t i = start; i < n && s.n < sizeof(out) - 1200; i++) {
            const alm_msg_t *m = alm_get(&alm, i);
            if (peer && m->from != peer && m->to != peer)
                continue;
            char f[12], t[12];
            num_id(m->from, f);
            if (m->to == NUCLEO_BROADCAST) strcpy(t, "^all"); else num_id(m->to, t);
            sb_add(&s, "%s{\"seq\":%u,\"t\":%u,\"dir\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",\"id\":%u,"
                   "\"channel\":%u,\"portnum\":%u", first ? "" : ",", (unsigned)m->seq, (unsigned)m->t,
                   m->tx ? "tx" : "rx", f, t, (unsigned)m->id, m->ch, m->port);
            if (m->pki) sb_add(&s, ",\"pki\":true");
            if (!m->tx) sb_add(&s, ",\"rssi\":%d,\"snr\":%.2f", m->rssi, m->snr);
            const uint8_t *pl;
            size_t pll;
            if (alm_payload(m, &pl, &pll)) {
                if (m->port == TOQUE_PORT) {
                    char b[ALM_DATA * 2];
                    b64enc(pl, pll, b);
                    sb_add(&s, ",\"payload\":\"%s\"", b);
                    toque_json(&s, pl, pll);
                } else if (m->port == PORT_TEXT) {
                    char txt[ALM_DATA + 1];
                    memcpy(txt, pl, pll);
                    txt[pll] = 0;
                    sb_add(&s, ",\"text\":");
                    sb_str(&s, txt);
                } else {
                    char b[ALM_DATA * 2];
                    b64enc(pl, pll, b);
                    sb_add(&s, ",\"payload\":\"%s\"", b);
                }
            }
            sb_add(&s, "}");
            first = 0;
        }
        sb_add(&s, "]}");
    }
    client_send(c, out, s.n);
}

static void handle_cmd(client_t *c, char *line)
{
    char cmd[32], req[64] = "", out[2048], text[512];
    sb_t s = {out, 0, sizeof(out)};
    double d;
    if (!json_str(line, "cmd", cmd, sizeof(cmd))) {
        sb_add(&s, "{\"ok\":false,\"error\":\"falta cmd\"}");
        client_send(c, out, s.n);
        return;
    }
    if (json_str(line, "req", req, sizeof(req))) {
        /* se devuelve tal cual para que la app sepa a qué pregunta corresponde la respuesta */
    }
    sb_add(&s, "{\"req\":");
    sb_str(&s, req);
    num_bad = 0;
    if (!strcmp(cmd, "send_text")) {
        uint32_t to;
        uint8_t ch = (uint8_t)json_u(line, "channel", 0, NUCLEO_MAX_CHANNELS - 1);
        if (num_bad)
            sb_add(&s, ",\"ok\":false,\"error\":\"channel no válido\"}");
        else if (!json_str(line, "text", text, sizeof(text)) || !parse_dest(line, &to))
            sb_add(&s, ",\"ok\":false,\"error\":\"faltan text/to\"}");
        else if (to != NUCLEO_BROADCAST && nuc.has_keys && (!nucleo_node(&nuc, to) || !nucleo_node(&nuc, to)->has_key))
            sb_add(&s, ",\"ok\":false,\"error\":\"sin clave pública del destino (aún no se ha oído su NodeInfo)\"}");
        else {
            uint32_t id = nucleo_send_text(&nuc, to, ch, text, (uint8_t)json_bool(line, "want_ack"));
            if (id) sb_add(&s, ",\"ok\":true,\"id\":%u}", (unsigned)id);
            else sb_add(&s, ",\"ok\":false,\"error\":\"no se puede enviar (módem no listo, canal o longitud)\"}");
        }
    } else if (!strcmp(cmd, "send_toque")) {
        /* {"cmd":"send_toque","codigo":1,"puesto":4,"especie":1,"cantidad":1,"to":"^all"} (ver toque.h) */
        toque_t t;
        memset(&t, 0, sizeof(t));
        t.version = TOQUE_VERSION;
        uint32_t to = NUCLEO_BROADCAST, reply = 0;
        uint8_t ch = (uint8_t)json_u(line, "channel", 0, NUCLEO_MAX_CHANNELS - 1);
        double la, lo;
        const uint32_t M = 0xFFFFFFFFu;
        t.codigo = (uint8_t)json_u(line, "codigo", 0, 255);
        if (json_num(line, "puesto", &d)) { t.puesto = json_u(line, "puesto", 0, M); t.has |= TQ_PUESTO; }
        if (json_num(line, "especie", &d)) { t.especie = json_u(line, "especie", 0, M); t.has |= TQ_ESPECIE; }
        if (json_num(line, "cantidad", &d)) { t.cantidad = json_u(line, "cantidad", 0, M); t.has |= TQ_CANTIDAD; }
        if (json_num(line, "perro", &d)) { t.perro = json_u(line, "perro", 0, M); t.has |= TQ_PERRO; }
        if (json_num(line, "contesta", &d)) { t.contesta = json_u(line, "contesta", 0, M); t.has |= TQ_CONTESTA; }
        if (json_num(line, "sexo", &d)) { t.sexo = json_u(line, "sexo", 0, M); t.has |= TQ_SEXO; }
        if (json_num(line, "modalidad", &d)) { t.modalidad = json_u(line, "modalidad", 0, M); t.has |= TQ_MODALIDAD; }
        reply = json_u(line, "reply_id", 0, M);
        if (json_pos(line, &la, &lo)) {
            t.lat_e5 = (int32_t)(la * 1e5 + (la < 0 ? -0.5 : 0.5));
            t.lon_e5 = (int32_t)(lo * 1e5 + (lo < 0 ? -0.5 : 0.5));
            t.has |= TQ_POS;
        }
        char dst[16];
        if (json_str(line, "to", dst, sizeof(dst)) && !parse_dest(line, &to))
            to = 0;
        uint8_t pl[TOQUE_MAX];
        size_t n = num_bad ? 0 : toque_codificar(&t, pl);
        if (num_bad) {
            sb_add(&s, ",\"ok\":false,\"error\":\"algún número no es válido o está fuera de rango\"}");
        } else if (!n || !to) {
            sb_add(&s, ",\"ok\":false,\"error\":\"codigo (1-%d) o to no válidos\"}", TOQUE_CODIGOS - 1);
        } else if (t.codigo == TOQUE_EMERGENCIA && !(t.has & TQ_POS)) {
            sb_add(&s, ",\"ok\":false,\"error\":\"la emergencia lleva siempre posición (lat, lon)\"}");
        } else {
            /* fin de batida y emergencia: con confirmación, y además como texto para las apps oficiales */
            int importante = toque_con_texto(t.codigo);
            uint8_t wa = json_find(line, "want_ack") ? (uint8_t)json_bool(line, "want_ack") : (uint8_t)importante;
            uint32_t id = nucleo_send_toque(&nuc, to, ch, pl, n, reply, wa);
            if (!id) {
                sb_add(&s, ",\"ok\":false,\"error\":\"no se puede enviar (módem no listo, canal o clave del destino)\"}");
            } else {
                sb_add(&s, ",\"ok\":true,\"id\":%u,\"bytes\":%zu", (unsigned)id, n);
                if (importante) {
                    toque_texto(&t, text, sizeof(text));
                    uint32_t tid = nucleo_send_text(&nuc, to, ch, text, wa);
                    if (tid) sb_add(&s, ",\"text_id\":%u", (unsigned)tid);
                }
                sb_add(&s, "}");
            }
        }
    } else if (!strcmp(cmd, "send_position")) {
        double lat, lon, alt = 0;
        uint8_t ch = (uint8_t)json_u(line, "channel", 0, NUCLEO_MAX_CHANNELS - 1);
        int hay = json_pos(line, &lat, &lon);
        if (json_num(line, "alt", &alt) && !(alt > -1e6 && alt < 1e6))
            num_bad = 1;
        if (num_bad)
            sb_add(&s, ",\"ok\":false,\"error\":\"channel, lat, lon o alt fuera de rango\"}");
        else if (!hay)
            sb_add(&s, ",\"ok\":false,\"error\":\"faltan lat/lon\"}");
        else {
            uint32_t id = nucleo_send_position(&nuc, ch, (int32_t)(lat * 1e7), (int32_t)(lon * 1e7), (int32_t)alt, (uint32_t)time(0));
            if (id) sb_add(&s, ",\"ok\":true,\"id\":%u}", (unsigned)id);
            else sb_add(&s, ",\"ok\":false,\"error\":\"módem no listo\"}");
        }
    } else if (!strcmp(cmd, "info")) {
        char id[12];
        num_id(nuc.my_num, id);
        sb_add(&s, ",\"ok\":true,\"ready\":%s,\"node\":\"%s\",\"long_name\":", nuc.configured ? "true" : "false", id);
        sb_str(&s, nuc.long_name);
        sb_add(&s, ",\"short_name\":");
        sb_str(&s, nuc.short_name);
        sb_add(&s, ",\"freq_hz\":%u,\"preset\":", (unsigned)nuc.freq_hz);
        sb_str(&s, nucleo_preset_name(nuc.preset));
        sb_add(&s, ",\"role\":%d,\"hop_limit\":%u,\"channel_util\":%.1f", nuc.role, nuc.hop_limit, nucleo_channel_util(&nuc));
        if (nuc.has_keys) {
            char k[48];
            b64enc(nuc.pub_key, 32, k);
            sb_add(&s, ",\"public_key\":\"%s\"", k);
        }
        sb_add(&s, ",\"store\":%s}", alm_on ? "true" : "false");
    } else if (!strcmp(cmd, "nodes")) {
        sb_add(&s, ",\"ok\":true,\"nodes\":[");
        int first = 1;
        uint32_t t = io_now(0);
        for (int i = 0; i < NUCLEO_MAX_NODES; i++) {
            const nucleo_node_t *nd = &nuc.nodes[i];
            if (!nd->used) continue;
            char id[12];
            num_id(nd->num, id);
            sb_add(&s, "%s{\"node\":\"%s\",\"long_name\":", first ? "" : ",", id);
            sb_str(&s, nd->long_name);
            sb_add(&s, ",\"short_name\":");
            sb_str(&s, nd->short_name);
            sb_add(&s, ",\"snr\":%.2f,\"heard_s_ago\":%u", nd->snr, (unsigned)((t - nd->last_heard_ms) / 1000));
            if (nd->has_key) {
                char k[48];
                b64enc(nd->public_key, 32, k);
                sb_add(&s, ",\"public_key\":\"%s\"", k);
            }
            sb_add(&s, "}");
            first = 0;
        }
        sb_add(&s, "]}");
    } else if (!strcmp(cmd, "status")) {
        nucleo_request_status(&nuc);   /* la respuesta llega como evento "status" a todas las apps */
        sb_add(&s, ",\"ok\":true}");
    } else if (!strcmp(cmd, "history") || !strcmp(cmd, "outbox") || !strcmp(cmd, "outbox_del")) {
        if (!alm_on) {
            sb_add(&s, ",\"ok\":false,\"error\":\"almacén desactivado (nodod -D)\"}");
        } else {
            store_cmd(c, cmd, line, req);
            return;
        }
    } else if (!strcmp(cmd, "forget")) {   /* olvidar un nodo y su clave pública (p. ej. se ha reinstalado) */
        uint32_t num;
        if (!parse_dest(line, &num) || num == NUCLEO_BROADCAST || nucleo_forget_node(&nuc, num) != 0)
            sb_add(&s, ",\"ok\":false,\"error\":\"nodo desconocido (to = \\\"!xxxxxxxx\\\")\"}");
        else
            sb_add(&s, ",\"ok\":true}");
    } else if (!strcmp(cmd, "subscribe")) {
        c->want_packets = json_bool(line, "packets");
        sb_add(&s, ",\"ok\":true,\"packets\":%s}", c->want_packets ? "true" : "false");
    } else {
        sb_add(&s, ",\"ok\":false,\"error\":\"cmd desconocido\"}");
    }
    client_send(c, out, s.n);
}

static void client_read(client_t *c)
{
    if (c->mt) {   /* app de Meshtastic: ToRadio con el marco de StreamAPI */
        uint8_t b[1024];
        ssize_t r = read(c->fd, b, sizeof(b));
        if (r <= 0) {
            if (r < 0 && (errno == EAGAIN || errno == EINTR))
                return;
            client_close(c);
            return;
        }
        for (ssize_t i = 0; i < r && c->fd >= 0; i++) {
            const uint8_t *m;
            size_t l;
            if (mtapi_stream_push(&c->st, b[i], &m, &l))
                mtapi_toradio(&c->api, m, l);
        }
        if (c->api.closed)
            client_close(c);
        return;
    }
    ssize_t r = read(c->fd, c->in + c->in_n, sizeof(c->in) - c->in_n - 1);
    if (r <= 0) {
        if (r < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        client_close(c);
        return;
    }
    c->in_n += (size_t)r;
    c->in[c->in_n] = 0;
    char *start = c->in, *nl;
    while ((nl = strchr(start, '\n'))) {
        *nl = 0;
        if (nl > start)
            handle_cmd(c, start);
        if (c->fd < 0)
            return;
        start = nl + 1;
    }
    size_t rest = c->in_n - (size_t)(start - c->in);
    memmove(c->in, start, rest);
    c->in_n = rest;
    if (c->in_n >= sizeof(c->in) - 1) {   /* línea demasiado larga */
        fprintf(stderr, "nodod: línea demasiado larga, app desconectada\n");
        client_close(c);
    }
}

/* ------------------------------------------------------------------ puerto serie y socket */
/* Módem por red: "tcp://host:puerto" (módem por WiFi, puerto serie reenviado o el aire virtual del simulador) */
static int open_tcp(const char *addr)
{
    char host[128];
    const char *colon = strrchr(addr, ':');
    if (!colon || (size_t)(colon - addr) >= sizeof(host)) {
        errno = EINVAL;
        return -1;
    }
    memcpy(host, addr, (size_t)(colon - addr));
    host[colon - addr] = 0;
    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, colon + 1, &hints, &res) != 0) {
        errno = EHOSTUNREACH;
        return -1;
    }
    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));   /* tramas pequeñas: sin esperas de Nagle */
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

static int open_serial(const char *dev)
{
    if (!strncmp(dev, "tcp://", 6))
        return open_tcp(dev + 6);
    int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    /* uso exclusivo: ningún otro programa puede abrir el módem mientras el servicio lo tiene */
    if (flock(fd, LOCK_EX | LOCK_NB) < 0 || ioctl(fd, TIOCEXCL) < 0) {
        fprintf(stderr, "nodod: %s está en uso por otro programa\n", dev);
        close(fd);
        return -2;
    }
    struct termios t;
    if (tcgetattr(fd, &t) < 0) {
        close(fd);
        return -1;
    }
    cfmakeraw(&t);
    cfsetispeed(&t, B115200);
    cfsetospeed(&t, B115200);
    t.c_cflag |= CLOCAL | CREAD;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(fd, TCSANOW, &t);
    /* DTR y RTS a la vez: en las Heltec el circuito de auto-reset deja EN e IO0 altos -> arranque normal */
    int bits = TIOCM_DTR | TIOCM_RTS;
    ioctl(fd, TIOCMBIS, &bits);
    tcflush(fd, TCIOFLUSH);
    return fd;
}

static int open_socket(const char *path)
{
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(a.sun_path))
        return -1;
    strcpy(a.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    /* si ya hay un servicio escuchando, no se le pisa el socket */
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
        fprintf(stderr, "nodod: ya hay un servicio en %s\n", path);
        close(fd);
        return -2;
    }
    close(fd);
    unlink(path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }
    chmod(path, 0660);   /* el usuario y su grupo */
    return fd;
}

/* API de Meshtastic: "puerto", "host:puerto" u "off" */
static int open_mt_listen(const char *spec)
{
    char host[64] = "127.0.0.1";
    const char *port = spec, *colon = strrchr(spec, ':');
    if (colon) {
        size_t l = (size_t)(colon - spec);
        if (l >= sizeof(host)) return -1;
        memcpy(host, spec, l);
        host[l] = 0;
        port = colon + 1;
    }
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    if (getaddrinfo(host, port, &hints, &res) != 0)
        return -1;
    int fd = socket(res->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), one = 1;
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, res->ai_addr, res->ai_addrlen) < 0 || listen(fd, 4) < 0) {
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(res);
    return fd;
}

static void on_signal(int s) { (void)s; stop = 1; }

static int b64val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}
static int b64dec(const char *s, uint8_t *out, size_t cap)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (; *s && *s != '='; s++) {
        int v = b64val((unsigned char)*s);
        if (v < 0) return -1;
        acc = ((acc << 6) | (uint32_t)v) & 0xFFFFFF;   /* sólo hacen falta los últimos 14 bits */
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap) return -1;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return (int)n;
}

/* Clave privada del nodo: un fichero con la clave en base64 (permisos 600). Si no existe, se crea con 32 bytes de
 * /dev/urandom. Es la identidad del nodo para los mensajes directos: si se pierde, los demás nodos la rechazarán
 * hasta que lo olviden (como un nodo Meshtastic reinstalado). */
static int mkdirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    return 0;
}

static int load_key(const char *path, uint8_t priv[32])
{
    char line[128];
    FILE *f = fopen(path, "r");
    if (f) {
        int ok = fgets(line, sizeof(line), f) != 0;
        fclose(f);
        line[strcspn(line, "\r\n")] = 0;
        if (!ok || b64dec(line, priv, 32) != 32) {
            fprintf(stderr, "nodod: el fichero de clave %s no es válido\n", path);
            return -1;
        }
        return 0;
    }
    if (errno != ENOENT || mkdirs(path) != 0) {
        fprintf(stderr, "nodod: no se puede leer ni crear la clave %s: %s\n", path, strerror(errno));
        return -1;
    }
    int r = open("/dev/urandom", O_RDONLY);
    if (r < 0 || read(r, priv, 32) != 32) {
        fprintf(stderr, "nodod: no se puede leer /dev/urandom\n");
        if (r >= 0) close(r);
        return -1;
    }
    close(r);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        fprintf(stderr, "nodod: no se puede crear la clave %s: %s\n", path, strerror(errno));
        return -1;
    }
    char k[48];
    b64enc(priv, 32, k);
    dprintf(fd, "%s\n", k);
    close(fd);
    fprintf(stderr, "nodod: clave nueva del nodo en %s\n", path);
    return 0;
}

/* La app ha cambiado la configuración: se guarda entera (fichero nuevo + rename, para no dejarlo a medias) */
static void config_save(void *user)
{
    (void)user;
    if (!config_path)
        return;
    uint8_t buf[NUCLEO_CONFIG_MAX];
    size_t n = nucleo_config_save(&nuc, buf, sizeof(buf));
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.nuevo", config_path);
    FILE *f = n ? fopen(tmp, "wb") : 0;
    int ok = f && fwrite(buf, 1, n, f) == n;
    if (f && fclose(f) != 0)
        ok = 0;
    if (!ok || rename(tmp, config_path) != 0) {
        if (f)
            unlink(tmp);
        fprintf(stderr, "nodod: no se puede guardar la configuración en %s: %s\n", config_path, strerror(errno));
        return;
    }
    fprintf(stderr, "nodod: configuración guardada en %s\n", config_path);
}

static int config_load(void)
{
    uint8_t buf[NUCLEO_CONFIG_MAX];
    FILE *f = fopen(config_path, "rb");
    if (!f)
        return errno == ENOENT ? 0 : -1;
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (nucleo_config_load(&nuc, buf, n) != 0) {
        fprintf(stderr, "nodod: la configuración de %s no es válida; se usan las opciones\n", config_path);
        return 0;
    }
    fprintf(stderr, "nodod: configuración cargada de %s (%s, %s)\n", config_path, nuc.long_name,
            nucleo_preset_name(nuc.preset));
    return 0;
}

static int parse_preset(const char *s, nucleo_preset_t *p)
{
    static const struct { const char *n; nucleo_preset_t p; } t[] = {
        {"longfast", NUCLEO_LONG_FAST}, {"longslow", NUCLEO_LONG_SLOW}, {"longmod", NUCLEO_LONG_MODERATE},
        {"mediumslow", NUCLEO_MEDIUM_SLOW}, {"mediumfast", NUCLEO_MEDIUM_FAST}, {"shortslow", NUCLEO_SHORT_SLOW},
        {"shortfast", NUCLEO_SHORT_FAST}, {"shortturbo", NUCLEO_SHORT_TURBO}};
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (!strcasecmp(s, t[i].n)) { *p = t[i].p; return 1; }
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
            "uso: nodod [-d /dev/ttyUSB0 | tcp://host:puerto] [-s socket] [-n nombre_largo] [-c corto] [-p preset] [-r eu868|eu433]\n"
            "           [-R client|client_mute|router] [-H saltos] [-P dBm] [-C nombre_canal0] [-k psk_base64]\n"
            "           [-T [host:]puerto|off] [-K fichero_clave|off] [-D carpeta|on] [-S fichero|on] [-L lat,lon[,alt]] [-v]\n"
            "  presets: longfast longslow longmod mediumslow mediumfast shortslow shortfast shortturbo\n"
            "  -k: clave del canal 0 en base64 como la da la app de Meshtastic (AQ== = la de por defecto)\n"
            "  -K: clave privada del nodo para los mensajes directos cifrados (PKI); se crea si no existe.\n"
            "      Por defecto $XDG_STATE_HOME/nodo/clave (~/.local/state/nodo/clave). off: sin PKI.\n"
            "  -D: almacén (sólo en nodos elegidos: repetidor, refugio): historial que se entrega a quien se conecta\n"
            "      y directos propios que se reintentan al volver a oír al destinatario. on = ~/.local/state/nodo.\n"
            "      Lo guardado no se vuelve a difundir por la radio. Por defecto desactivado.\n"
            "  -S: guarda lo que se cambie desde la app (nombre, radio, rol, canales) y lo carga al arrancar, por\n"
            "      encima de -n -c -p -r -R -H -P -C -k. on = ~/.local/state/nodo/config. Por defecto no se guarda.\n"
            "  -L: posición fija del nodo (repetidor, refugio): manda sobre el GPS que comparta la app. Se reparte\n"
            "      cada 15 min por el primer canal con precisión de posición (en el canal con clave pública, ~3 km).\n"
            "  -T: API de cliente de Meshtastic por TCP para las apps oficiales (por defecto 127.0.0.1:4403;\n"
            "      0.0.0.0:4403 para el móvil por WiFi: SIN contraseña, cualquiera de la red puede usar el nodo)\n");
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/ttyUSB0", *lname = 0, *sname = 0, *chname = "", *psk_b64 = "AQ==", *mt_spec = "127.0.0.1:4403";
    const char *key_path = 0, *store_dir = 0;
    static char defkey[512];
    nucleo_preset_t preset = NUCLEO_LONG_FAST;
    nucleo_region_t region = NUCLEO_EU_868;
    nucleo_role_t role = NUCLEO_ROLE_CLIENT;
    int power = 20, hops = 3, opt, has_fixed = 0;
    int32_t fixed_lat = 0, fixed_lon = 0, fixed_alt = 0;
    static char defsock[108];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt) snprintf(defsock, sizeof(defsock), "%s/nodo.sock", rt);
    else snprintf(defsock, sizeof(defsock), "/tmp/nodo-%u.sock", (unsigned)getuid());
    sock_path = defsock;

    while ((opt = getopt(argc, argv, "d:s:n:c:p:r:R:H:P:C:k:T:K:D:S:L:vh")) != -1) {
        switch (opt) {
        case 'd': dev = optarg; break;
        case 's': sock_path = optarg; break;
        case 'n': lname = optarg; break;
        case 'c': sname = optarg; break;
        case 'p': if (!parse_preset(optarg, &preset)) { usage(); return 2; } break;
        case 'r':
            if (!strcasecmp(optarg, "eu868")) region = NUCLEO_EU_868;
            else if (!strcasecmp(optarg, "eu433")) region = NUCLEO_EU_433;
            else { usage(); return 2; }
            break;
        case 'R':
            if (!strcasecmp(optarg, "client")) role = NUCLEO_ROLE_CLIENT;
            else if (!strcasecmp(optarg, "client_mute")) role = NUCLEO_ROLE_CLIENT_MUTE;
            else if (!strcasecmp(optarg, "router")) role = NUCLEO_ROLE_ROUTER;
            else { usage(); return 2; }
            break;
        case 'H': hops = atoi(optarg); break;
        case 'P': power = atoi(optarg); break;
        case 'C': chname = optarg; break;
        case 'k': psk_b64 = optarg; break;
        case 'T': mt_spec = optarg; break;
        case 'K': key_path = optarg; break;
        case 'D': store_dir = optarg; break;
        case 'S': config_path = optarg; break;
        case 'L': {
            double la, lo, al = 0;
            if (sscanf(optarg, "%lf,%lf,%lf", &la, &lo, &al) < 2 || la < -90 || la > 90 || lo < -180 || lo > 180) {
                usage();
                return 2;
            }
            fixed_lat = (int32_t)(la * 1e7 + (la < 0 ? -0.5 : 0.5));
            fixed_lon = (int32_t)(lo * 1e7 + (lo < 0 ? -0.5 : 0.5));
            fixed_alt = (int32_t)al;
            has_fixed = 1;
            break;
        }
        case 'v': verbose = 1; break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++)
        clients[i].fd = -1;
    serial_fd = open_serial(dev);
    if (serial_fd < 0) {
        if (serial_fd == -1) fprintf(stderr, "nodod: no se puede abrir %s: %s\n", dev, strerror(errno));
        return 1;
    }
    listen_fd = open_socket(sock_path);
    if (listen_fd < 0) {
        if (listen_fd == -1) fprintf(stderr, "nodod: no se puede crear el socket %s: %s\n", sock_path, strerror(errno));
        return 1;
    }
    if (strcmp(mt_spec, "off")) {
        mt_fd = open_mt_listen(mt_spec);
        if (mt_fd < 0) {
            fprintf(stderr, "nodod: no se puede abrir la API de Meshtastic en %s: %s\n", mt_spec, strerror(errno));
            return 1;
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    nucleo_io_t io = {io_write, io_now, io_rand, io_event, 0};
    nucleo_init(&nuc, &io);
    nucleo_set_radio(&nuc, region, preset, (int8_t)power);
    nucleo_set_role(&nuc, role, (uint8_t)hops);
    uint8_t psk[32];
    int pl = b64dec(psk_b64, psk, sizeof(psk));
    if (pl < 0 || nucleo_set_channel(&nuc, 0, chname, psk, (size_t)pl) != 0) {
        fprintf(stderr, "nodod: canal o clave no válidos (la clave: 0, 1, 16 o 32 bytes en base64)\n");
        return 2;
    }
    if (lname || sname)
        nucleo_set_owner(&nuc, lname ? lname : "Nodo", sname ? sname : "");
    if (!key_path) {
        const char *st = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
        if (st && *st) snprintf(defkey, sizeof(defkey), "%s/nodo/clave", st);
        else snprintf(defkey, sizeof(defkey), "%s/.local/state/nodo/clave", home ? home : ".");
        key_path = defkey;
    }
    if (has_fixed)
        nucleo_set_position(&nuc, fixed_lat, fixed_lon, fixed_alt, 0, 1);
    if (config_path) {
        static char defcfg[512];
        if (!strcmp(config_path, "on")) {
            const char *st = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
            if (st && *st) snprintf(defcfg, sizeof(defcfg), "%s/nodo/config", st);
            else snprintf(defcfg, sizeof(defcfg), "%s/.local/state/nodo/config", home ? home : ".");
            config_path = defcfg;
        }
        if (mkdirs(config_path) != 0 || config_load() != 0) {
            fprintf(stderr, "nodod: no se puede usar la configuración %s: %s\n", config_path, strerror(errno));
            return 1;
        }
    }
    if (store_dir) {
        static char defdir[512];
        if (!strcmp(store_dir, "on")) {
            const char *st = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
            if (st && *st) snprintf(defdir, sizeof(defdir), "%s/nodo", st);
            else snprintf(defdir, sizeof(defdir), "%s/.local/state/nodo", home ? home : ".");
            store_dir = defdir;
        }
        if (mkdirs(store_dir) != 0 || alm_open(&alm, store_dir) != 0) {
            fprintf(stderr, "nodod: no se puede abrir el almacén en %s: %s\n", store_dir, strerror(errno));
            return 1;
        }
        alm_on = 1;
        fprintf(stderr, "nodod: almacén en %s (%zu mensajes guardados)\n", store_dir, alm_count(&alm));
    }
    if (strcmp(key_path, "off")) {
        uint8_t priv[32];
        if (load_key(key_path, priv) != 0)
            return 1;
        nucleo_set_private_key(&nuc, priv);
        memset(priv, 0, sizeof(priv));
    }
    fprintf(stderr, "nodod: módem en %s, apps en %s%s%s\n", dev, sock_path,
            mt_fd >= 0 ? ", apps de Meshtastic en " : "", mt_fd >= 0 ? mt_spec : "");

    while (!stop) {
        struct pollfd pf[3 + MAX_CLIENTS];
        int np = 0, map[MAX_CLIENTS];
        pf[np++] = (struct pollfd){serial_fd, POLLIN, 0};
        pf[np++] = (struct pollfd){listen_fd, POLLIN, 0};
        pf[np++] = (struct pollfd){mt_fd, POLLIN, 0};   /* fd -1: poll lo ignora */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            map[i] = -1;
            if (clients[i].fd >= 0) {
                map[i] = np;
                pf[np++] = (struct pollfd){clients[i].fd, (short)(POLLIN | (clients[i].out_n ? POLLOUT : 0)), 0};
            }
        }
        int r = poll(pf, (nfds_t)np, 100);
        if (r < 0 && errno != EINTR)
            break;
        if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "nodod: se ha perdido el módem (¿desenchufado?)\n");
            break;
        }
        if (pf[0].revents & POLLIN) {
            uint8_t b[512];
            ssize_t n = read(serial_fd, b, sizeof(b));
            if (n > 0)
                nucleo_feed(&nuc, b, (size_t)n);
        }
        for (int k = 1; k <= 2; k++) {
            if (!(pf[k].revents & POLLIN))
                continue;
            int fd = accept4(pf[k].fd, 0, 0, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0)
                continue;
            int slot = -1;
            for (int i = 0; i < MAX_CLIENTS; i++)
                if (clients[i].fd < 0) { slot = i; break; }
            if (slot < 0) {
                const char *m = "{\"event\":\"error\",\"error\":\"demasiadas apps conectadas\"}\n";
                if (k == 1 && write(fd, m, strlen(m)) < 0) { /* nada */ }
                close(fd);
                continue;
            }
            client_t *c = &clients[slot];
            memset(c, 0, sizeof(*c));
            c->fd = fd;
            if (k == 2) {
                int one = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                c->mt = 1;
                mtapi_init(&c->api, &nuc, mt_send, unix_time, c);
                mtapi_on_config_change(&c->api, config_save);
                mtapi_stream_init(&c->st);
            }
            if (verbose) fprintf(stderr, "nodod: app%s conectada\n", k == 2 ? " de Meshtastic" : "");
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (map[i] < 0 || clients[i].fd < 0)
                continue;
            short ev = pf[map[i]].revents;
            if (ev & (POLLERR | POLLNVAL)) { client_close(&clients[i]); continue; }
            if (ev & (POLLIN | POLLHUP)) client_read(&clients[i]);
            if (clients[i].fd >= 0 && clients[i].out_n && (ev & POLLOUT)) {
                ssize_t w = write(clients[i].fd, clients[i].out, clients[i].out_n);
                if (w > 0) {
                    memmove(clients[i].out, clients[i].out + w, clients[i].out_n - (size_t)w);
                    clients[i].out_n -= (size_t)w;
                } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
                    client_close(&clients[i]);
                }
            }
        }
        nucleo_tick(&nuc);
        if (alm_on) {
            static time_t last_tick;
            for (int i = 0; i < MAX_CLIENTS; i++)
                if (clients[i].fd >= 0)
                    replay_step(&clients[i]);
            if (time(0) - last_tick >= 5) {
                last_tick = time(0);
                outbox_tick();
            }
        }
    }

    /* sin host la placa no hace nada: se deja la radio en reposo al salir */
    uint8_t wire[MP_MAX_WIRE];
    size_t w = mp_frame_build(MP_STANDBY, 0, 0, 0, wire);
    io_write(0, wire, w);
    if (strncmp(dev, "tcp://", 6)) tcdrain(serial_fd);
    unlink(sock_path);
    fprintf(stderr, "nodod: parado\n");
    return 0;
}
