/* mcd: servicio del nodo LoRa compatible con MeshCore, para Linux (PC o Raspberry Pi). GPL-3.0-or-later.
 * Gemelo de nodod (Meshtastic), aparte de él: abre su propio módem y su propio socket (meshcore.sock) y habla la
 * MISMA API JSON (../../docs/SERVICIO.md), para que nuestras apps funcionen con las dos redes sin cambios. Lo que es
 * distinto en MeshCore está en ../../docs/MESHCORE.md ("Misma API JSON que nodod").
 *
 *   mcd [-d /dev/ttyUSB0 | tcp://host:puerto] [-s socket] [-n nombre] [-R client|repeater] [-P dBm]
 *       [-f MHz] [-b kHz] [-S sf] [-C "#canal"]... [-K clave|-] [-E carpeta] [-D carpeta|on] [-L lat,lon] [-v]
 */
#define _GNU_SOURCE   /* accept4, cfmakeraw */
#include "mc.h"
#include "api_mc_mt.h"
#include "almacen.h"
#include "toque.h"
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
#define PORT_TEXT 1
/* Toques por GRP_DATA: tipo de datos del rango de pruebas de MeshCore (FF00-FFFE, sin registrar; cuando se publique,
 * hay que pedir un número en docs/number_allocations.md de MeshCore), con el remitente delante (api_mc_mt.h). */
#define DATA_TOQUE MCMT_DATA_PRIVATE
#define BCAST 0xFFFFFFFFu

typedef struct {
    int fd;
    char in[CLIENT_IN];
    size_t in_n;
    char out[CLIENT_OUT];
    size_t out_n;
    int want_packets;
    int mt;                /* 1 = app de Meshtastic por la API de cliente (TCP) */
    mcmt_t api;
    mcmt_stream_t st;
} client_t;

static client_t clients[MAX_CLIENTS];
static int serial_fd = -1, listen_fd = -1, mt_fd = -1, verbose = 0;
static volatile sig_atomic_t stop = 0;
static mc_t mc;
static almacen_t alm;
static int alm_on = 0;
static const char *sock_path;
static char state_dir[480];
static int contacts_dirty = 0;

/* ------------------------------------------------------------------ E/S del núcleo */
static void io_write(void *u, const uint8_t *b, size_t n)
{
    (void)u;
    while (n) {
        ssize_t w = write(serial_fd, b, n);
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            fprintf(stderr, "mcd: error escribiendo al módem: %s\n", strerror(errno));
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
static uint32_t io_unix(void *u)
{
    (void)u;
    time_t t = time(0);
    return t > 1700000000 ? (uint32_t)t : 0;   /* reloj sin poner (Pi sin red ni RTC): que el núcleo se apañe */
}
static int urandom(void *p, size_t n)
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    int ok = fd >= 0 && read(fd, p, n) == (ssize_t)n;
    if (fd >= 0)
        close(fd);
    return ok ? 0 : -1;
}
static uint32_t io_rand(void *u)
{
    (void)u;
    uint32_t r;
    if (urandom(&r, sizeof(r)))
        r = (uint32_t)time(0) ^ (uint32_t)io_now(0);
    return r;
}

/* ------------------------------------------------------------------ JSON mínimo (como en nodod) */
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
static void sb_str(sb_t *s, const char *t)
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
            else if (*v == 'u') {
                unsigned cp = 0;
                for (int i = 1; i <= 4; i++)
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
        acc = ((acc << 6) | (uint32_t)v) & 0xFFFFFF;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap) return -1;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return (int)n;
}
static int hexdec(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (isxdigit((unsigned char)s[0]) && isxdigit((unsigned char)s[1])) {
        if (n >= cap) return -1;
        unsigned v;
        sscanf(s, "%2x", &v);
        out[n++] = (uint8_t)v;
        s += 2;
    }
    return *s ? -1 : (int)n;
}
static void hexenc(const uint8_t *in, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", in[i]);
    out[2 * n] = 0;
}

/* ------------------------------------------------------------------ clientes */
static void client_close(client_t *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        if (verbose) fprintf(stderr, "mcd: app desconectada\n");
    }
    c->fd = -1;
}
static void client_send(client_t *c, const char *line, size_t n)
{
    if (c->fd < 0)
        return;
    if (c->out_n + n + 1 > CLIENT_OUT) {
        fprintf(stderr, "mcd: app lenta, desconectada\n");
        client_close(c);
        return;
    }
    memcpy(c->out + c->out_n, line, n);
    c->out_n += n;
    c->out[c->out_n++] = '\n';
}
static void mt_send(void *user, const uint8_t *msg, size_t len)
{
    client_t *c = user;
    if (c->fd < 0)
        return;
    if (c->out_n + len + 4 > CLIENT_OUT) {
        fprintf(stderr, "mcd: app de Meshtastic lenta, desconectada\n");
        client_close(c);
        return;
    }
    c->out_n += mcmt_stream_frame(msg, len, (uint8_t *)c->out + c->out_n);
}
static uint32_t unix_time_cb(void *user)
{
    (void)user;
    return io_unix(0);
}
static void broadcast(const char *line, size_t n, int is_packet)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && !clients[i].mt && (!is_packet || clients[i].want_packets))
            client_send(&clients[i], line, n);
}

/* ------------------------------------------------------------------ identificadores */
/* "!a1b2c3d4" = los 4 primeros bytes de la clave pública */
static void node_id(const uint8_t *pub, char out[12]) { snprintf(out, 12, "!%08x", (unsigned)mc_short_id(pub)); }
static void num_id(uint32_t num, char out[12]) { snprintf(out, 12, "!%08x", (unsigned)num); }
static uint32_t my_id(void) { return mc_short_id(mc.pub); }
static uint32_t pkt_id(const mc_pkt_t *p)
{
    return ((uint32_t)p->hash[0] << 24) | ((uint32_t)p->hash[1] << 16) | ((uint32_t)p->hash[2] << 8) | p->hash[3];
}
static const char *type_name(uint8_t t)
{
    static const char *n[] = {"none", "chat", "repeater", "room", "sensor"};
    return t < 5 ? n[t] : "?";
}
static void short_name(const char *name, char out[5])
{
    size_t i = 0, o = 0;
    while (name[i] && o < 4) {   /* hasta 4 caracteres (UTF-8 enteros) */
        size_t l = ((uint8_t)name[i] & 0x80) == 0 ? 1 : ((uint8_t)name[i] & 0xE0) == 0xC0 ? 2 : ((uint8_t)name[i] & 0xF0) == 0xE0 ? 3 : 4;
        if (o + l > 4)
            break;
        memcpy(out + o, name + i, l);
        o += l;
        i += l;
    }
    out[o] = 0;
}

/* Destino: "^all" = canal; "!a1b2c3d4" = contacto por prefijo de clave; "public_key" (hex o base64) = clave entera.
 * Devuelve 1 = canal, 0 = contacto (*ci), -1 desconocido, -2 ambiguo, -3 mal escrito. */
static int parse_dest(const char *line, int *ci)
{
    char t[96];
    uint8_t k[32];
    *ci = -1;
    if (json_str(line, "public_key", t, sizeof(t))) {
        int n = strlen(t) == 64 ? hexdec(t, k, 32) : b64dec(t, k, 32);
        if (n != 32)
            return -3;
        *ci = mc_contact_by_pub(&mc, k, 32);
        return *ci >= 0 ? 0 : -1;
    }
    if (!json_str(line, "to", t, sizeof(t)) || !strcmp(t, "^all") || !strcmp(t, "broadcast"))
        return 1;
    if (t[0] != '!' || strlen(t) != 9 || hexdec(t + 1, k, 4) != 4)
        return -3;
    *ci = mc_contact_by_pub(&mc, k, 4);
    return *ci >= 0 ? 0 : *ci;
}
static const char *dest_error(int r)
{
    return r == -2 ? "hay varios contactos con ese id: usa public_key"
         : r == -3 ? "to no válido (\\\"^all\\\" o \\\"!a1b2c3d4\\\")"
                   : "contacto desconocido (aún no se ha oído su anuncio)";
}

/* ------------------------------------------------------------------ contactos guardados (como el companion) */
static void contacts_save(void)
{
    char path[520], tmp[530];
    snprintf(path, sizeof(path), "%s/contactos", state_dir);
    snprintf(tmp, sizeof(tmp), "%s.nuevo", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    for (int i = 0; i < MC_MAX_CONTACTS; i++) {
        const mc_contact_t *c = mc_contact(&mc, i);
        if (!c)
            continue;
        char pk[65], nm[64], ph[2 * MC_MAX_PATH + 1] = "-";
        hexenc(c->pub, 32, pk);
        b64enc((const uint8_t *)c->name, strlen(c->name), nm);
        if (c->out_path_len != MC_PATH_UNKNOWN) {
            size_t pb = (size_t)((c->out_path_len >> 6) + 1) * (c->out_path_len & 63);
            if (pb)
                hexenc(c->out_path, pb, ph);
        }
        fprintf(f, "%s %u %u %u %d %d %u %s %s\n", pk, c->type, c->flags, (unsigned)c->last_advert, (int)c->lat,
                (int)c->lon, c->out_path_len, ph, nm[0] ? nm : "-");
    }
    if (fclose(f) == 0 && rename(tmp, path) == 0)
        contacts_dirty = 0;
    else
        unlink(tmp);
}
static void contacts_load(void)
{
    char path[520], line[512];
    snprintf(path, sizeof(path), "%s/contactos", state_dir);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        char pk[80], ph[200], nm[80];
        unsigned type, flags, la, pl;
        int lat, lon;
        uint8_t pub[32], path_b[MC_MAX_PATH], name[MC_NAME] = {0};
        if (sscanf(line, "%79s %u %u %u %d %d %u %199s %79s", pk, &type, &flags, &la, &lat, &lon, &pl, ph, nm) != 9 ||
            hexdec(pk, pub, 32) != 32)
            continue;
        int nl = strcmp(nm, "-") ? b64dec(nm, name, MC_NAME - 1) : 0;
        if (nl < 0)
            continue;
        name[nl] = 0;
        int plen = strcmp(ph, "-") ? hexdec(ph, path_b, sizeof(path_b)) : 0;
        int i = mc_contact_add(&mc, pub, (const char *)name, (uint8_t)type, la, lat, lon,
                               plen < 0 ? MC_PATH_UNKNOWN : (uint8_t)pl, path_b);
        if (i >= 0) {
            mc.contacts[i].flags = (uint8_t)flags;
            n++;
        }
    }
    fclose(f);
    fprintf(stderr, "mcd: %d contactos cargados\n", n);
}

/* ------------------------------------------------------------------ almacén (historial, como nodod -D) */
/* Se guarda en el mismo formato que nodod: un protobuf Data {1: portnum, 2: carga}. */
static size_t data_pb(uint16_t port, const uint8_t *p, size_t len, uint8_t *out)
{
    size_t k = 0;
    out[k++] = 0x08;
    if (port < 128) out[k++] = (uint8_t)port;
    else { out[k++] = (uint8_t)(port | 0x80); out[k++] = (uint8_t)(port >> 7); }
    out[k++] = 0x12;
    out[k++] = (uint8_t)len;
    memcpy(out + k, p, len);
    return k + len;
}
static void store(int tx, uint32_t from, uint32_t to, uint32_t id, uint16_t port, uint8_t ch, const mc_pkt_t *pk,
                  const uint8_t *p, size_t len)
{
    if (!alm_on || len > ALM_DATA - 8)
        return;
    alm_msg_t m;
    memset(&m, 0, sizeof(m));
    m.t = (uint32_t)time(0);
    m.tx = (uint8_t)tx;
    m.from = from;
    m.to = to;
    m.id = id;
    m.port = port;
    m.ch = ch;
    m.pki = to != BCAST;
    if (pk) {
        m.rssi = pk->rssi;
        m.snr = pk->snr;
        m.hop_start = pk->hops == 0xFF ? 0 : pk->hops;
    }
    m.len = (uint8_t)data_pb(port, p, len, m.data);
    alm_add(&alm, &m);
}

/* ------------------------------------------------------------------ eventos del núcleo */
/* Lo común de los eventos de paquete, con los nombres de nodod */
static void pkt_json(sb_t *s, const mc_pkt_t *p, const char *from, uint32_t to, uint16_t port)
{
    char t[12];
    if (to == BCAST) strcpy(t, "^all"); else num_id(to, t);
    if (from) sb_add(s, "\"from\":\"%s\"", from);
    else sb_add(s, "\"from\":null");
    sb_add(s, ",\"to\":\"%s\",\"id\":%u,\"rssi\":%d,\"snr\":%.2f", t, (unsigned)pkt_id(p), p->rssi, p->snr);
    if (p->hops == 0xFF) sb_add(s, ",\"hops\":null,\"hop_start\":0,\"hop_limit\":0");
    else sb_add(s, ",\"hops\":%u,\"hop_start\":%u,\"hop_limit\":0", p->hops, p->hops);
    sb_add(s, ",\"channel\":%d,\"portnum\":%u,\"network\":\"meshcore\"", p->channel >= 0 ? p->channel : 0, port);
    if (to != BCAST) sb_add(s, ",\"pki\":true");
}
/* ,"toque":{...},"text":"..." */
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

/* Mensaje de canal "nombre: texto": MeshCore no dice quién lo manda, sólo el nombre que pone el remitente.
 * Si un único contacto se llama así, se da su id en "from" (sin garantía: el nombre no va firmado). */
static const char *split_sender(const char *text, char *name, size_t cap, int *ci)
{
    const char *sep = strstr(text, ": ");
    *ci = -1;
    name[0] = 0;
    if (!sep || (size_t)(sep - text) >= cap)
        return text;
    memcpy(name, text, (size_t)(sep - text));
    name[sep - text] = 0;
    for (int i = 0; i < MC_MAX_CONTACTS; i++) {
        const mc_contact_t *c = mc_contact(&mc, i);
        if (c && !strcmp(c->name, name)) {
            if (*ci >= 0) { *ci = -1; break; }
            *ci = i;
        }
    }
    return sep + 2;
}

static void contact_json(sb_t *s, const mc_contact_t *c)
{
    char id[12], k[48], sn[5];
    node_id(c->pub, id);
    b64enc(c->pub, 32, k);
    short_name(c->name, sn);
    sb_add(s, "\"node\":\"%s\",\"user_id\":\"%s\",\"long_name\":", id, id);
    sb_str(s, c->name);
    sb_add(s, ",\"short_name\":");
    sb_str(s, sn);
    sb_add(s, ",\"public_key\":\"%s\",\"node_type\":\"%s\",\"hw_model\":0,\"network\":\"meshcore\"", k, type_name(c->type));
    if (c->lat || c->lon)
        sb_add(s, ",\"lat\":%.6f,\"lon\":%.6f", c->lat / 1e6, c->lon / 1e6);
    if (c->out_path_len == MC_PATH_UNKNOWN)
        sb_add(s, ",\"path\":null");
    else {
        char ph[2 * MC_MAX_PATH + 1] = "";
        size_t pb = (size_t)((c->out_path_len >> 6) + 1) * (c->out_path_len & 63);
        hexenc(c->out_path, pb, ph);
        sb_add(s, ",\"path\":\"%s\",\"path_hops\":%u", ph, c->out_path_len & 63);
    }
    sb_add(s, ",\"last_advert\":%u", (unsigned)c->last_advert);
}

static void io_event(void *u, const mc_event_t *ev)
{
    (void)u;
    static char buf[2048];
    sb_t s = {buf, 0, sizeof(buf)};
    int is_packet = 0;
    char id[12];
    const mc_pkt_t *p = &ev->pkt;
    switch (ev->type) {
    case MC_EV_READY:
        num_id(ev->u.ready.my_id, id);
        sb_add(&s, "{\"event\":\"ready\",\"node\":\"%s\",\"num\":%u,\"freq_hz\":%u,\"power_dbm\":%d,\"preset\":\"meshcore\","
                   "\"network\":\"meshcore\"}",
               id, (unsigned)ev->u.ready.my_id, (unsigned)ev->u.ready.freq_hz, ev->u.ready.power);
        fprintf(stderr, "mcd: listo, nodo %s (%s) en %.3f MHz, %d dBm\n", id, mc.name, ev->u.ready.freq_hz / 1e6,
                ev->u.ready.power);
        break;
    case MC_EV_MODEM_ERROR:
        sb_add(&s, "{\"event\":\"modem_error\",\"error\":");
        sb_str(&s, ev->u.text);
        sb_add(&s, "}");
        fprintf(stderr, "mcd: el módem rechaza la configuración: %s\n", ev->u.text);
        break;
    case MC_EV_TEXT: {
        const char *text = ev->u.text;
        char from[12], name[MC_NAME];
        int ci = p->contact;
        uint32_t to = BCAST;
        if (p->channel < 0) {   /* directo */
            node_id(mc.contacts[ci].pub, from);
            to = my_id();
            store(0, mc_short_id(mc.contacts[ci].pub), to, pkt_id(p), PORT_TEXT, 0, p, (const uint8_t *)text,
                  strlen(text));
        } else {
            store(0, 0, BCAST, pkt_id(p), PORT_TEXT, (uint8_t)p->channel, p, (const uint8_t *)text, strlen(text));
            text = split_sender(text, name, sizeof(name), &ci);
            if (ci >= 0) node_id(mc.contacts[ci].pub, from);
        }
        sb_add(&s, "{\"event\":\"text\",");
        pkt_json(&s, p, ci >= 0 ? from : 0, to, PORT_TEXT);
        if (p->channel >= 0 && name[0]) {
            sb_add(&s, ",\"from_name\":");
            sb_str(&s, name);
        }
        sb_add(&s, ",\"sender_time\":%u,\"text\":", (unsigned)p->sender_time);
        sb_str(&s, text);
        sb_add(&s, "}");
        break;
    }
    case MC_EV_DATA:
        if (ev->u.data.type != DATA_TOQUE) {
            sb_add(&s, "{\"event\":\"data\",");
            pkt_json(&s, p, 0, BCAST, 0);
            char b[MC_MAX_PAYLOAD * 2];
            b64enc(ev->u.data.data, ev->u.data.len, b);
            sb_add(&s, ",\"data_type\":%u,\"payload\":\"%s\"}", ev->u.data.type, b);
            break;
        }
    {
        const uint8_t *tp;
        size_t tl;
        uint32_t from = mcmt_data_unwrap(ev->u.data.data, ev->u.data.len, &tp, &tl);
        if (!from)
            break;
        num_id(from, id);
        store(0, from, BCAST, pkt_id(p), TOQUE_PORT, (uint8_t)p->channel, p, tp, tl);
        sb_add(&s, "{\"event\":\"toque\",");
        pkt_json(&s, p, id, BCAST, TOQUE_PORT);
        toque_json(&s, tp, tl);
        sb_add(&s, "}");
        break;
    }
    case MC_EV_ADVERT: {
        const mc_contact_t *c = ev->u.advert.c;
        node_id(c->pub, id);
        sb_add(&s, "{\"event\":\"nodeinfo\",\"from\":\"%s\",\"to\":\"^all\",\"id\":%u,\"rssi\":%d,\"snr\":%.2f,",
               id, (unsigned)pkt_id(p), p->rssi, p->snr);
        if (p->hops == 0xFF) sb_add(&s, "\"hops\":null,");
        else sb_add(&s, "\"hops\":%u,\"hop_start\":%u,\"hop_limit\":0,", p->hops, p->hops);
        contact_json(&s, c);
        sb_add(&s, ",\"is_new\":%s,\"stored\":%s}", ev->u.advert.is_new ? "true" : "false",
               ev->u.advert.contact >= 0 ? "true" : "false");
        if (c->lat || c->lon) {   /* la posición va dentro del anuncio: se da también como evento position */
            broadcast(buf, s.n, 0);
            s.n = 0;
            sb_add(&s, "{\"event\":\"position\",\"from\":\"%s\",\"to\":\"^all\",\"id\":%u,\"rssi\":%d,\"snr\":%.2f,"
                       "\"lat\":%.7f,\"lon\":%.7f,\"alt\":0,\"time\":%u,\"network\":\"meshcore\"}",
                   id, (unsigned)pkt_id(p), p->rssi, p->snr, c->lat / 1e6, c->lon / 1e6, (unsigned)c->last_advert);
        }
        contacts_dirty = 1;
        break;
    }
    case MC_EV_PATH: {
        const mc_contact_t *c = mc_contact(&mc, ev->u.path.contact);
        if (!c)
            return;
        sb_add(&s, "{\"event\":\"path\",");
        contact_json(&s, c);
        sb_add(&s, "}");
        contacts_dirty = 1;
        break;
    }
    case MC_EV_PACKET: {
        static const char *tn[] = {"REQ", "RESPONSE", "TXT_MSG", "ACK", "ADVERT", "GRP_TXT", "GRP_DATA", "ANON_REQ",
                                   "PATH", "TRACE", "MULTIPART", "CONTROL", "?", "?", "?", "RAW_CUSTOM"};
        static const char *rn[] = {"transport_flood", "flood", "direct", "transport_direct"};
        char raw[MP_MAX_LORA * 2];
        is_packet = 1;
        b64enc(p->raw, p->raw_len, raw);
        sb_add(&s, "{\"event\":\"packet\",\"id\":%u,\"type\":\"%s\",\"route\":\"%s\",\"rssi\":%d,\"snr\":%.2f,",
               (unsigned)pkt_id(p), tn[p->type & 15], rn[p->route & 3], p->rssi, p->snr);
        if (p->hops == 0xFF) sb_add(&s, "\"hops\":null");
        else sb_add(&s, "\"hops\":%u", p->hops);
        sb_add(&s, ",\"raw\":\"%s\",\"network\":\"meshcore\"}", raw);
        break;
    }
    case MC_EV_TX_RESULT: {
        static const char *st[] = {"sent", "duty_cycle", "too_long", "not_configured", "busy", "cancelled", "queue_full", "radio_error"};
        sb_add(&s, "{\"event\":\"tx_result\",\"id\":%u,\"status\":\"%s\",\"airtime_ms\":%u}", (unsigned)ev->u.tx.id,
               ev->u.tx.status < 8 ? st[ev->u.tx.status] : "?", ev->u.tx.toa_ms);
        break;
    }
    case MC_EV_STATUS: {
        const mp_status_t *m = &ev->u.status;
        sb_add(&s, "{\"event\":\"status\",\"uptime_s\":%u,\"airtime_hour_ms\":%u,\"airtime_limit_hour_ms\":%u,"
                   "\"rx_ok\":%u,\"rx_crc_err\":%u,\"tx_ok\":%u,\"queue\":%u,\"batt_mv\":%u}",
               (unsigned)m->uptime_s, (unsigned)m->tx_air_hour_ms, (unsigned)m->tx_limit_hour_ms, (unsigned)m->rx_ok,
               (unsigned)m->rx_crc_err, (unsigned)m->tx_ok, m->queue, m->batt_mv);
        break;
    }
    case MC_EV_ACK: {
        const mc_contact_t *c = mc_contact(&mc, ev->u.ack.contact);
        if (c) node_id(c->pub, id);
        else num_id(my_id(), id);
        sb_add(&s, "{\"event\":\"ack\",\"id\":%u,\"from\":\"%s\",\"error\":%u,\"implicit\":%s,\"rtt_ms\":%u}",
               (unsigned)ev->u.ack.id, id, ev->u.ack.error, ev->u.ack.implicit ? "true" : "false",
               (unsigned)ev->u.ack.rtt_ms);
        break;
    }
    case MC_EV_LOG:
        if (verbose) fprintf(stderr, "mcd: %s\n", ev->u.text);
        sb_add(&s, "{\"event\":\"log\",\"text\":");
        sb_str(&s, ev->u.text);
        sb_add(&s, "}");
        break;
    }
    if (s.n)
        broadcast(buf, s.n, is_packet);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].mt)
            mcmt_event(&clients[i].api, ev);
}

/* ------------------------------------------------------------------ órdenes */
static void history_cmd(client_t *c, const char *line, const char *req)
{
    static char out[CLIENT_OUT / 2];
    sb_t s = {out, 0, sizeof(out)};
    sb_add(&s, "{\"req\":");
    sb_str(&s, req);
    uint32_t since = json_u(line, "since", 0, 0xFFFFFFFFu), peer = 0;
    int limit = (int)json_u(line, "limit", 50, 500);
    if (limit < 1) limit = 1;
    char ps[16];
    if (json_str(line, "peer", ps, sizeof(ps)))
        peer = (uint32_t)strtoul(ps[0] == '!' ? ps + 1 : ps, 0, 16);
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
        if (m->to == BCAST) strcpy(t, "^all"); else num_id(m->to, t);
        sb_add(&s, "%s{\"seq\":%u,\"t\":%u,\"dir\":\"%s\",", first ? "" : ",", (unsigned)m->seq, (unsigned)m->t,
               m->tx ? "tx" : "rx");
        if (m->from) { num_id(m->from, f); sb_add(&s, "\"from\":\"%s\"", f); }
        else sb_add(&s, "\"from\":null");
        sb_add(&s, ",\"to\":\"%s\",\"id\":%u,\"channel\":%u,\"portnum\":%u,\"network\":\"meshcore\"", t, (unsigned)m->id,
               m->ch, m->port);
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
            } else {
                char txt[ALM_DATA + 1], name[MC_NAME];
                memcpy(txt, pl, pll);
                txt[pll] = 0;
                const char *body = txt;
                if (m->to == BCAST && !m->tx) {
                    int ci;
                    body = split_sender(txt, name, sizeof(name), &ci);
                    if (name[0]) { sb_add(&s, ",\"from_name\":"); sb_str(&s, name); }
                }
                sb_add(&s, ",\"text\":");
                sb_str(&s, body);
            }
        }
        sb_add(&s, "}");
        first = 0;
    }
    sb_add(&s, "]}");
    client_send(c, out, s.n);
}

static void handle_cmd(client_t *c, char *line)
{
    char cmd[32], req[64] = "", out[CLIENT_OUT / 4], text[512];
    sb_t s = {out, 0, sizeof(out)};
    if (!json_str(line, "cmd", cmd, sizeof(cmd))) {
        sb_add(&s, "{\"ok\":false,\"error\":\"falta cmd\"}");
        client_send(c, out, s.n);
        return;
    }
    json_str(line, "req", req, sizeof(req));
    sb_add(&s, "{\"req\":");
    sb_str(&s, req);
    num_bad = 0;
    if (!strcmp(cmd, "send_text")) {
        uint8_t ch = (uint8_t)json_u(line, "channel", 0, MC_MAX_CHANNELS - 1), err = 0;
        int ci, r = parse_dest(line, &ci);
        if (num_bad)
            sb_add(&s, ",\"ok\":false,\"error\":\"channel no válido\"}");
        else if (!json_str(line, "text", text, sizeof(text)) || !text[0])
            sb_add(&s, ",\"ok\":false,\"error\":\"falta text\"}");
        else if (r < 0)
            sb_add(&s, ",\"ok\":false,\"error\":\"%s\"}", dest_error(r));
        else {
            uint32_t id = r == 1 ? mc_send_channel_text(&mc, ch, text, (uint8_t)json_bool(line, "want_ack"), &err)
                                 : mc_send_text(&mc, ci, text, &err);
            if (id) {
                sb_add(&s, ",\"ok\":true,\"id\":%u}", (unsigned)id);
                if (r == 1) {
                    char full[MC_MAX_TEXT + MC_NAME + 4];
                    snprintf(full, sizeof(full), "%s: %s", mc.name, text);
                    store(1, my_id(), BCAST, id, PORT_TEXT, ch, 0, (const uint8_t *)full, strlen(full));
                } else {
                    store(1, my_id(), mc_short_id(mc.contacts[ci].pub), id, PORT_TEXT, 0, 0, (const uint8_t *)text,
                          strlen(text));
                }
            } else {
                sb_add(&s, ",\"ok\":false,\"error\":\"%s\",\"code\":%u}",
                       err == MC_ERR_TOO_LARGE ? "texto demasiado largo" : err == MC_ERR_NO_CHANNEL ? "canal sin configurar"
                       : err == MC_ERR_QUEUE_FULL ? "demasiados envíos pendientes" : "módem no listo", err);
            }
        }
    } else if (!strcmp(cmd, "send_toque")) {
        toque_t t;
        memset(&t, 0, sizeof(t));
        t.version = TOQUE_VERSION;
        uint8_t ch = (uint8_t)json_u(line, "channel", 0, MC_MAX_CHANNELS - 1), err = 0;
        double la, lo, d;
        const uint32_t M = 0xFFFFFFFFu;
        int ci, r = parse_dest(line, &ci);
        t.codigo = (uint8_t)json_u(line, "codigo", 0, 255);
        if (json_num(line, "puesto", &d)) { t.puesto = json_u(line, "puesto", 0, M); t.has |= TQ_PUESTO; }
        if (json_num(line, "especie", &d)) { t.especie = json_u(line, "especie", 0, M); t.has |= TQ_ESPECIE; }
        if (json_num(line, "cantidad", &d)) { t.cantidad = json_u(line, "cantidad", 0, M); t.has |= TQ_CANTIDAD; }
        if (json_num(line, "perro", &d)) { t.perro = json_u(line, "perro", 0, M); t.has |= TQ_PERRO; }
        if (json_num(line, "contesta", &d)) { t.contesta = json_u(line, "contesta", 0, M); t.has |= TQ_CONTESTA; }
        if (json_num(line, "sexo", &d)) { t.sexo = json_u(line, "sexo", 0, M); t.has |= TQ_SEXO; }
        if (json_num(line, "modalidad", &d)) { t.modalidad = json_u(line, "modalidad", 0, M); t.has |= TQ_MODALIDAD; }
        if (json_pos(line, &la, &lo)) {
            t.lat_e5 = (int32_t)(la * 1e5 + (la < 0 ? -0.5 : 0.5));
            t.lon_e5 = (int32_t)(lo * 1e5 + (lo < 0 ? -0.5 : 0.5));
            t.has |= TQ_POS;
        }
        uint8_t pl[TOQUE_MAX];
        size_t n = num_bad ? 0 : toque_codificar(&t, pl);
        if (num_bad)
            sb_add(&s, ",\"ok\":false,\"error\":\"algún número no es válido o está fuera de rango\"}");
        else if (!n)
            sb_add(&s, ",\"ok\":false,\"error\":\"codigo (1-%d) no válido\"}", TOQUE_CODIGOS - 1);
        else if (r != 1)
            sb_add(&s, ",\"ok\":false,\"error\":\"en MeshCore los toques van por canal (to = \\\"^all\\\")\"}");
        else if (t.codigo == TOQUE_EMERGENCIA && !(t.has & TQ_POS))
            sb_add(&s, ",\"ok\":false,\"error\":\"la emergencia lleva siempre posición (lat, lon)\"}");
        else {
            int importante = toque_con_texto(t.codigo);
            uint8_t wa = json_find(line, "want_ack") ? (uint8_t)json_bool(line, "want_ack") : (uint8_t)importante;
            uint8_t w[TOQUE_MAX + MCMT_DATA_HDR];
            uint32_t id = mc_send_channel_data(&mc, ch, DATA_TOQUE, w, mcmt_data_wrap(my_id(), pl, n, w), wa, &err);
            if (!id) {
                sb_add(&s, ",\"ok\":false,\"error\":\"no se puede enviar (módem no listo o canal)\",\"code\":%u}", err);
            } else {
                store(1, my_id(), BCAST, id, TOQUE_PORT, ch, 0, pl, n);
                sb_add(&s, ",\"ok\":true,\"id\":%u,\"bytes\":%zu", (unsigned)id, n);
                if (importante) {   /* también como texto, para las apps de MeshCore */
                    toque_texto(&t, text, sizeof(text));
                    uint32_t tid = mc_send_channel_text(&mc, ch, text, wa, &err);
                    if (tid) sb_add(&s, ",\"text_id\":%u", (unsigned)tid);
                }
                sb_add(&s, "}");
            }
        }
    } else if (!strcmp(cmd, "send_position")) {
        sb_add(&s, ",\"ok\":false,\"error\":\"en MeshCore la posición va en el anuncio: orden advert con lat y lon\"}");
    } else if (!strcmp(cmd, "advert")) {
        double la, lo;
        if (json_pos(line, &la, &lo))
            mc_set_position(&mc, (int32_t)(la * 1e6), (int32_t)(lo * 1e6), 1);
        if (json_bool(line, "clear_position"))
            mc_set_position(&mc, 0, 0, 0);
        if (num_bad)
            sb_add(&s, ",\"ok\":false,\"error\":\"lat/lon fuera de rango\"}");
        else if (mc_send_advert(&mc, json_find(line, "flood") ? (uint8_t)json_bool(line, "flood") : 1) != 0)
            sb_add(&s, ",\"ok\":false,\"error\":\"módem no listo\"}");
        else
            sb_add(&s, ",\"ok\":true}");
    } else if (!strcmp(cmd, "info")) {
        char id[12], k[48];
        num_id(my_id(), id);
        b64enc(mc.pub, 32, k);
        sb_add(&s, ",\"ok\":true,\"ready\":%s,\"node\":\"%s\",\"long_name\":", mc.configured ? "true" : "false", id);
        sb_str(&s, mc.name);
        char sn[5];
        short_name(mc.name, sn);
        sb_add(&s, ",\"short_name\":");
        sb_str(&s, sn);
        sb_add(&s, ",\"freq_hz\":%u,\"bw_hz\":%u,\"sf\":%u,\"cr\":%u,\"preset\":\"meshcore\",\"role\":\"%s\","
                   "\"public_key\":\"%s\",\"network\":\"meshcore\",\"store\":%s",
               (unsigned)mc.freq_hz, (unsigned)mc.bw_hz, mc.sf, mc.cr, mc.role == MC_ROLE_REPEATER ? "repeater" : "client",
               k, alm_on ? "true" : "false");
        if (mc.has_pos)
            sb_add(&s, ",\"lat\":%.6f,\"lon\":%.6f", mc.lat / 1e6, mc.lon / 1e6);
        sb_add(&s, ",\"channels\":[");
        int first = 1;
        for (int i = 0; i < MC_MAX_CHANNELS; i++)
            if (mc.ch[i].keylen) {
                sb_add(&s, "%s{\"index\":%d,\"name\":", first ? "" : ",", i);
                sb_str(&s, mc.ch[i].name);
                sb_add(&s, "}");
                first = 0;
            }
        sb_add(&s, "]}");
    } else if (!strcmp(cmd, "nodes")) {
        sb_add(&s, ",\"ok\":true,\"nodes\":[");
        int first = 1;
        uint32_t t = io_now(0);
        for (int i = 0; i < MC_MAX_CONTACTS && s.n < sizeof(out) - 700; i++) {
            const mc_contact_t *ct = mc_contact(&mc, i);
            if (!ct)
                continue;
            sb_add(&s, "%s{", first ? "" : ",");
            contact_json(&s, ct);
            if (ct->heard_ms) sb_add(&s, ",\"snr\":%.2f,\"heard_s_ago\":%u", ct->snr, (unsigned)((t - ct->heard_ms) / 1000));
            if (ct->hops != 0xFF) sb_add(&s, ",\"hops\":%u", ct->hops);
            sb_add(&s, "}");
            first = 0;
        }
        sb_add(&s, "]}");
    } else if (!strcmp(cmd, "status")) {
        mc_request_status(&mc);
        sb_add(&s, ",\"ok\":true}");
    } else if (!strcmp(cmd, "history")) {
        if (!alm_on) {
            sb_add(&s, ",\"ok\":false,\"error\":\"almacén desactivado (mcd -D)\"}");
        } else {
            history_cmd(c, line, req);
            return;
        }
    } else if (!strcmp(cmd, "outbox") || !strcmp(cmd, "outbox_del")) {
        sb_add(&s, ",\"ok\":false,\"error\":\"en MeshCore no hay directos pendientes guardados (todavía)\"}");
    } else if (!strcmp(cmd, "forget") || !strcmp(cmd, "reset_path")) {
        int ci, r = parse_dest(line, &ci);
        if (r != 0)
            sb_add(&s, ",\"ok\":false,\"error\":\"%s\"}", r == 1 ? "falta to" : dest_error(r));
        else {
            if (!strcmp(cmd, "forget")) mc_contact_forget(&mc, ci);
            else mc_contact_reset_path(&mc, ci);
            contacts_dirty = 1;
            sb_add(&s, ",\"ok\":true}");
        }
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
    if (c->mt) {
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
            if (mcmt_stream_push(&c->st, b[i], &m, &l))
                mcmt_toradio(&c->api, m, l);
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
    if (c->in_n >= sizeof(c->in) - 1) {
        fprintf(stderr, "mcd: línea demasiado larga, app desconectada\n");
        client_close(c);
    }
}

/* ------------------------------------------------------------------ módem y socket (como nodod) */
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
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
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
    if (flock(fd, LOCK_EX | LOCK_NB) < 0 || ioctl(fd, TIOCEXCL) < 0) {
        fprintf(stderr, "mcd: %s está en uso por otro programa (¿nodod?)\n", dev);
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
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
        fprintf(stderr, "mcd: ya hay un servicio en %s\n", path);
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
    chmod(path, 0660);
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

static void contacts_changed(void *user)
{
    (void)user;
    contacts_dirty = 1;
}

static void on_signal(int s) { (void)s; stop = 1; }

static int mkdirs(const char *path)   /* crea las carpetas de path (hasta la última '/') */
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

/* Identidad del nodo: la clave privada de 64 bytes de MeshCore, en base64 (permisos 600). Se crea si no existe. */
static int load_key(const char *path, uint8_t prv[MC_PRV_KEY])
{
    char line[160];
    FILE *f = fopen(path, "r");
    if (f) {
        int ok = fgets(line, sizeof(line), f) != 0;
        fclose(f);
        line[strcspn(line, "\r\n")] = 0;
        uint8_t pub[32];
        if (!ok || b64dec(line, prv, MC_PRV_KEY) != MC_PRV_KEY) {
            fprintf(stderr, "mcd: el fichero de clave %s no es válido\n", path);
            return -1;
        }
        mc_ed25519_derive_pub(prv, pub);
        if (!mc_identity_ok(pub)) {
            fprintf(stderr, "mcd: la clave de %s da un id reservado (00/FF)\n", path);
            return -1;
        }
        return 0;
    }
    if (errno != ENOENT || mkdirs(path) != 0) {
        fprintf(stderr, "mcd: no se puede leer ni crear la clave %s: %s\n", path, strerror(errno));
        return -1;
    }
    uint8_t seed[32], pub[32];
    do {   /* LocalIdentity: el primer byte de la clave pública no puede ser 00 ni FF */
        if (urandom(seed, sizeof(seed))) {
            fprintf(stderr, "mcd: no se puede leer /dev/urandom\n");
            return -1;
        }
        mc_ed25519_keypair(seed, prv, pub);
    } while (!mc_identity_ok(pub));
    memset(seed, 0, sizeof(seed));
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        fprintf(stderr, "mcd: no se puede crear la clave %s: %s\n", path, strerror(errno));
        return -1;
    }
    char k[100];
    b64enc(prv, MC_PRV_KEY, k);
    dprintf(fd, "%s\n", k);
    close(fd);
    fprintf(stderr, "mcd: clave nueva del nodo en %s\n", path);
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
            "uso: mcd [-d /dev/ttyUSB0 | tcp://host:puerto] [-s socket] [-n nombre] [-R client|repeater] [-P dBm]\n"
            "         [-f MHz] [-b kHz] [-S sf] [-C \"#canal\"]... [-K fichero_clave] [-E carpeta] [-D carpeta|on]\n"
            "         [-L lat,lon] [-A horas] [-T [host:]puerto|off] [-v]\n"
            "  Radio por defecto: la de MeshCore en Europa (869,618 MHz, 62,5 kHz, SF8), 14 dBm.\n"
            "  -R: client (por defecto, como el companion de MeshCore: no repite) o repeater.\n"
            "  -C: canal \"#nombre\" (clave sacada del nombre, como las apps de MeshCore). El 0 es Public.\n"
            "  -E: carpeta de estado (clave y contactos). Por defecto $XDG_STATE_HOME/meshcore\n"
            "      (~/.local/state/meshcore). -K: fichero de clave (por defecto <carpeta>/clave).\n"
            "  -D: historial (como nodod -D). on = la carpeta de estado. Por defecto desactivado.\n"
            "  -L: posición fija que va en el anuncio.  -A: anuncio por inundación cada tantas horas (12).\n"
            "  -T: API de cliente de Meshtastic para sus apps (por defecto 127.0.0.1:4404, para no chocar con nodod en\n"
            "      4403; 0.0.0.0:4404 para el móvil por WiFi: SIN contraseña). off: sin ella.\n");
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/ttyUSB0", *name = 0, *key_path = 0, *store_dir = 0, *estado = 0, *mt_spec = "127.0.0.1:4404";
    const char *chans[MC_MAX_CHANNELS];
    int nchans = 0, power = 14, sf = 8, opt;
    double freq = 869.618, bw = 62.5, advert_h = 12;
    mc_role_t role = MC_ROLE_CLIENT;
    int has_pos = 0;
    double plat = 0, plon = 0;
    static char defsock[108];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt) snprintf(defsock, sizeof(defsock), "%s/meshcore.sock", rt);
    else snprintf(defsock, sizeof(defsock), "/tmp/meshcore-%u.sock", (unsigned)getuid());
    sock_path = defsock;

    while ((opt = getopt(argc, argv, "d:s:n:R:P:f:b:S:C:K:E:D:L:A:T:vh")) != -1) {
        switch (opt) {
        case 'd': dev = optarg; break;
        case 's': sock_path = optarg; break;
        case 'n': name = optarg; break;
        case 'R':
            if (!strcasecmp(optarg, "client")) role = MC_ROLE_CLIENT;
            else if (!strcasecmp(optarg, "repeater")) role = MC_ROLE_REPEATER;
            else { usage(); return 2; }
            break;
        case 'P': power = atoi(optarg); break;
        case 'f': freq = atof(optarg); break;
        case 'b': bw = atof(optarg); break;
        case 'S': sf = atoi(optarg); break;
        case 'C':
            if (nchans + 1 >= MC_MAX_CHANNELS || optarg[0] != '#') { usage(); return 2; }
            chans[nchans++] = optarg;
            break;
        case 'K': key_path = optarg; break;
        case 'E': estado = optarg; break;
        case 'D': store_dir = optarg; break;
        case 'L':
            if (sscanf(optarg, "%lf,%lf", &plat, &plon) != 2 || plat < -90 || plat > 90 || plon < -180 || plon > 180) {
                usage();
                return 2;
            }
            has_pos = 1;
            break;
        case 'A': advert_h = atof(optarg); break;
        case 'T': mt_spec = optarg; break;
        case 'v': verbose = 1; break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }
    if (sf < 5 || sf > 12 || bw <= 0 || freq <= 0 || advert_h < 0) {
        usage();
        return 2;
    }
    if (estado)
        snprintf(state_dir, sizeof(state_dir), "%s", estado);
    else {
        const char *st = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
        if (st && *st) snprintf(state_dir, sizeof(state_dir), "%s/meshcore", st);
        else snprintf(state_dir, sizeof(state_dir), "%s/.local/state/meshcore", home ? home : ".");
    }
    char dirslash[500];
    snprintf(dirslash, sizeof(dirslash), "%s/", state_dir);
    if (mkdirs(dirslash) != 0) {
        fprintf(stderr, "mcd: no se puede crear %s: %s\n", state_dir, strerror(errno));
        return 1;
    }
    static char defkey[520];
    if (!key_path) {
        snprintf(defkey, sizeof(defkey), "%s/clave", state_dir);
        key_path = defkey;
    }

    for (int i = 0; i < MAX_CLIENTS; i++)
        clients[i].fd = -1;
    mc_io_t io = {io_write, io_now, io_unix, io_rand, io_event, 0};
    mc_init(&mc, &io);
    mc_set_radio(&mc, (uint32_t)(freq * 1e6 + 0.5), (uint32_t)(bw * 1e3 + 0.5), (uint8_t)sf, 5, (int8_t)power);
    mc_set_role(&mc, role);
    mc.advert_interval_s = (uint32_t)(advert_h * 3600);
    for (int i = 0; i < nchans; i++)
        if (mc_set_hashtag_channel(&mc, (uint8_t)(i + 1), chans[i]) != 0) {
            fprintf(stderr, "mcd: canal %s no válido\n", chans[i]);
            return 2;
        }
    if (has_pos)
        mc_set_position(&mc, (int32_t)(plat * 1e6 + (plat < 0 ? -0.5 : 0.5)), (int32_t)(plon * 1e6 + (plon < 0 ? -0.5 : 0.5)), 1);
    uint8_t prv[MC_PRV_KEY];
    if (load_key(key_path, prv) != 0)
        return 1;
    mc_set_identity(&mc, prv);
    memset(prv, 0, sizeof(prv));
    if (name)
        mc_set_name(&mc, name);
    else {
        char d[12];
        snprintf(d, sizeof(d), "%08x", (unsigned)my_id());
        mc_set_name(&mc, d);
    }
    contacts_load();
    if (store_dir) {
        static char defdir[520];
        if (!strcmp(store_dir, "on")) {
            snprintf(defdir, sizeof(defdir), "%s", state_dir);
            store_dir = defdir;
        }
        char sl[530];
        snprintf(sl, sizeof(sl), "%s/", store_dir);
        if (mkdirs(sl) != 0 || alm_open(&alm, store_dir) != 0) {
            fprintf(stderr, "mcd: no se puede abrir el almacén en %s: %s\n", store_dir, strerror(errno));
            return 1;
        }
        alm_on = 1;
        fprintf(stderr, "mcd: almacén en %s (%zu mensajes guardados)\n", store_dir, alm_count(&alm));
    }

    serial_fd = open_serial(dev);
    if (serial_fd < 0) {
        if (serial_fd == -1) fprintf(stderr, "mcd: no se puede abrir %s: %s\n", dev, strerror(errno));
        return 1;
    }
    listen_fd = open_socket(sock_path);
    if (listen_fd < 0) {
        if (listen_fd == -1) fprintf(stderr, "mcd: no se puede crear el socket %s: %s\n", sock_path, strerror(errno));
        return 1;
    }
    if (strcmp(mt_spec, "off")) {
        mt_fd = open_mt_listen(mt_spec);
        if (mt_fd < 0) {
            fprintf(stderr, "mcd: no se puede abrir la API de Meshtastic en %s: %s\n", mt_spec, strerror(errno));
            return 1;
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    char id[12];
    num_id(my_id(), id);
    fprintf(stderr, "mcd: nodo %s (%s), módem en %s, apps en %s%s%s\n", id, mc.name, dev, sock_path,
            mt_fd >= 0 ? ", apps de Meshtastic en " : "", mt_fd >= 0 ? mt_spec : "");

    time_t last_save = time(0);
    while (!stop) {
        struct pollfd pf[3 + MAX_CLIENTS];
        int np = 0, map[MAX_CLIENTS];
        pf[np++] = (struct pollfd){serial_fd, POLLIN, 0};
        pf[np++] = (struct pollfd){listen_fd, POLLIN, 0};
        pf[np++] = (struct pollfd){mt_fd, POLLIN, 0};
        for (int i = 0; i < MAX_CLIENTS; i++) {
            map[i] = -1;
            if (clients[i].fd >= 0) {
                map[i] = np;
                pf[np++] = (struct pollfd){clients[i].fd, (short)(POLLIN | (clients[i].out_n ? POLLOUT : 0)), 0};
            }
        }
        int r = poll(pf, (nfds_t)np, 50);
        if (r < 0 && errno != EINTR)
            break;
        if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "mcd: se ha perdido el módem (¿desenchufado?)\n");
            break;
        }
        if (pf[0].revents & POLLIN) {
            uint8_t b[512];
            ssize_t n = read(serial_fd, b, sizeof(b));
            if (n > 0)
                mc_feed(&mc, b, (size_t)n);
        }
        for (int k = 1; k <= 2; k++) {
            if (!(pf[k].revents & POLLIN))
                continue;
            int fd = accept4(pf[k].fd, 0, 0, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd >= 0) {
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; i++)
                    if (clients[i].fd < 0) { slot = i; break; }
                if (slot < 0) {
                    const char *m = "{\"event\":\"error\",\"error\":\"demasiadas apps conectadas\"}\n";
                    if (k == 1 && write(fd, m, strlen(m)) < 0) { /* nada */ }
                    close(fd);
                } else {
                    client_t *c = &clients[slot];
                    memset(c, 0, sizeof(*c));
                    c->fd = fd;
                    if (k == 2) {
                        int one = 1;
                        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                        c->mt = 1;
                        mcmt_init(&c->api, &mc, mt_send, unix_time_cb, c);
                        c->api.changed = contacts_changed;
                        mcmt_stream_init(&c->st);
                    }
                    if (verbose) fprintf(stderr, "mcd: app%s conectada\n", k == 2 ? " de Meshtastic" : "");
                }
            }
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
        mc_tick(&mc);
        if (contacts_dirty && time(0) - last_save >= 5) {
            last_save = time(0);
            contacts_save();
        }
    }

    if (contacts_dirty)
        contacts_save();
    uint8_t wire[MP_MAX_WIRE];
    size_t w = mp_frame_build(MP_STANDBY, 0, 0, 0, wire);
    io_write(0, wire, w);
    if (strncmp(dev, "tcp://", 6)) tcdrain(serial_fd);
    unlink(sock_path);
    fprintf(stderr, "mcd: parado\n");
    return 0;
}
