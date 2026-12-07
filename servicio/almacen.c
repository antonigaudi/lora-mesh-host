/* Almacén del servicio: historial y bandeja de salida. Ver almacen.h. GPL-3.0-or-later. */
#define _GNU_SOURCE
#include "almacen.h"
#include "pb.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void path(const almacen_t *a, const char *name, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", a->dir, name);
}

static void hexput(FILE *f, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        fprintf(f, "%02x", b[i]);
}

static int hexget(const char *s, uint8_t *b, size_t cap)
{
    size_t n = 0;
    while (s[0] && s[1] && s[0] != '\n') {
        unsigned v;
        if (n >= cap || sscanf(s, "%2x", &v) != 1)
            return -1;
        b[n++] = (uint8_t)v;
        s += 2;
    }
    return (int)n;
}

static void ring_put(almacen_t *a, const alm_msg_t *m)
{
    size_t pos;
    if (a->n < ALM_RING) {
        pos = (a->head + a->n) % ALM_RING;
        a->n++;
    } else {
        pos = a->head;
        a->head = (a->head + 1) % ALM_RING;
    }
    a->ring[pos] = *m;
}

/* m seq t tx from to id ch port pki hop_start hop_limit rssi snr data */
static void write_msg(FILE *f, const alm_msg_t *m)
{
    fprintf(f, "m %u %u %u %08x %08x %08x %u %u %u %u %u %d %.2f ", (unsigned)m->seq, (unsigned)m->t, m->tx,
            (unsigned)m->from, (unsigned)m->to, (unsigned)m->id, m->ch, m->port, m->pki, m->hop_start, m->hop_limit,
            m->rssi, m->snr);
    hexput(f, m->data, m->len);
    fputc('\n', f);
}

static int read_msg(const char *l, alm_msg_t *m)
{
    unsigned seq, t, tx, from, to, id, ch, port, pki, hs, hl;
    int rssi, off = 0;
    float snr;
    if (sscanf(l, "m %u %u %u %x %x %x %u %u %u %u %u %d %f %n", &seq, &t, &tx, &from, &to, &id, &ch, &port, &pki, &hs,
               &hl, &rssi, &snr, &off) < 13 || !off)
        return 0;
    memset(m, 0, sizeof(*m));
    m->seq = seq; m->t = t; m->tx = (uint8_t)tx; m->from = from; m->to = to; m->id = id; m->ch = (uint8_t)ch;
    m->port = (uint16_t)port; m->pki = (uint8_t)pki; m->hop_start = (uint8_t)hs; m->hop_limit = (uint8_t)hl;
    m->rssi = (int16_t)rssi; m->snr = snr;
    int n = hexget(l + off, m->data, ALM_DATA);
    if (n <= 0)
        return 0;
    m->len = (uint8_t)n;
    return 1;
}

/* Reescribe el historial con lo que hay en memoria (se queda en ALM_RING líneas). */
static void compact(almacen_t *a)
{
    char p[512], tmp[520];
    path(a, "historial", p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : 0;
    if (!f)
        return;
    for (size_t i = 0; i < a->n; i++)
        write_msg(f, alm_get(a, i));
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, p);
    a->lines = (uint32_t)a->n;
}

static void open_log(almacen_t *a)
{
    char p[512];
    path(a, "historial", p, sizeof(p));
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0600);
    a->log = fd >= 0 ? fdopen(fd, "a") : 0;
}

static void save_state(almacen_t *a)
{
    if (!a->dir[0])
        return;
    char p[512], tmp[520];
    path(a, "estado", p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "app_seq %u\n", (unsigned)a->app_seq);
    fclose(f);
    rename(tmp, p);
}

int alm_open(almacen_t *a, const char *dir)
{
    memset(a, 0, sizeof(*a));
    a->ring = calloc(ALM_RING, sizeof(alm_msg_t));
    if (!a->ring)
        return -1;
    a->next_seq = 1;
    if (!dir)
        return 0;
    snprintf(a->dir, sizeof(a->dir), "%s", dir);
    if (mkdir(dir, 0700) != 0 && errno != EEXIST)
        return -1;
    char p[512], l[1024];
    path(a, "historial", p, sizeof(p));
    FILE *f = fopen(p, "r");
    if (f) {
        alm_msg_t m;
        while (fgets(l, sizeof(l), f)) {
            a->lines++;
            if (read_msg(l, &m)) {
                ring_put(a, &m);
                if (m.seq >= a->next_seq)
                    a->next_seq = m.seq + 1;
            }
        }
        fclose(f);
        if (a->lines > a->n)
            compact(a);
    }
    open_log(a);
    path(a, "estado", p, sizeof(p));
    f = fopen(p, "r");
    if (f) {
        unsigned v;
        if (fscanf(f, "app_seq %u", &v) == 1)
            a->app_seq = v;
        fclose(f);
    }
    path(a, "pendientes", p, sizeof(p));
    f = fopen(p, "r");
    if (f) {
        int k = 0;
        while (k < ALM_OUTBOX && fgets(l, sizeof(l), f)) {
            unsigned to, oid, tc, tl, ch, tries;
            int off = 0;
            alm_out_t *o = &a->out[k];
            if (sscanf(l, "o %x %x %u %u %u %u %n", &to, &oid, &tc, &tl, &ch, &tries, &off) < 6 || !off)
                continue;
            int n = hexget(l + off, o->data, ALM_DATA);
            if (n <= 0)
                continue;
            o->used = 1;
            o->to = to; o->orig_id = oid; o->cur_id = 0; o->t_created = tc; o->t_last = tl;
            o->ch = (uint8_t)ch; o->tries = (uint8_t)tries; o->len = (uint8_t)n;
            k++;
        }
        fclose(f);
    }
    return a->log ? 0 : -1;
}

const alm_msg_t *alm_add(almacen_t *a, const alm_msg_t *m)
{
    alm_msg_t c = *m;
    c.seq = a->next_seq++;
    ring_put(a, &c);
    if (a->log) {
        write_msg(a->log, &c);
        fflush(a->log);
        if (++a->lines > 2 * ALM_RING) {   /* que el fichero no crezca sin límite */
            fclose(a->log);
            compact(a);
            open_log(a);
        }
    }
    return alm_get(a, a->n - 1);
}

size_t alm_count(const almacen_t *a) { return a->n; }

const alm_msg_t *alm_get(const almacen_t *a, size_t i)
{
    return i < a->n ? &a->ring[(a->head + i) % ALM_RING] : 0;
}

void alm_set_app_seq(almacen_t *a, uint32_t seq)
{
    if (seq == a->app_seq)
        return;
    a->app_seq = seq;
    save_state(a);
}

void alm_out_save(almacen_t *a)
{
    if (!a->dir[0])
        return;
    char p[512], tmp[520];
    path(a, "pendientes", p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : 0;
    if (!f)
        return;
    for (int i = 0; i < ALM_OUTBOX; i++) {
        const alm_out_t *o = &a->out[i];
        if (!o->used)
            continue;
        fprintf(f, "o %08x %08x %u %u %u %u ", (unsigned)o->to, (unsigned)o->orig_id, (unsigned)o->t_created,
                (unsigned)o->t_last, o->ch, o->tries);
        hexput(f, o->data, o->len);
        fputc('\n', f);
    }
    fclose(f);
    rename(tmp, p);
}

alm_out_t *alm_out_add(almacen_t *a, uint32_t to, uint32_t id, uint8_t ch, const uint8_t *data, size_t len, uint32_t t)
{
    if (len > ALM_DATA)
        return 0;
    alm_out_t *o = 0;
    for (int i = 0; i < ALM_OUTBOX && !o; i++)
        if (!a->out[i].used)
            o = &a->out[i];
    if (!o) {   /* llena: fuera el más antiguo que no esté en vuelo */
        for (int i = 0; i < ALM_OUTBOX; i++)
            if (!a->out[i].in_flight && (!o || a->out[i].t_created < o->t_created))
                o = &a->out[i];
        if (!o)
            return 0;
    }
    memset(o, 0, sizeof(*o));
    o->used = 1;
    o->to = to;
    o->orig_id = o->cur_id = id;
    o->ch = ch;
    o->t_created = o->t_last = t;
    o->len = (uint8_t)len;
    memcpy(o->data, data, len);
    alm_out_save(a);
    return o;
}

alm_out_t *alm_out_by_id(almacen_t *a, uint32_t cur_id)
{
    if (!cur_id)
        return 0;
    for (int i = 0; i < ALM_OUTBOX; i++)
        if (a->out[i].used && a->out[i].cur_id == cur_id)
            return &a->out[i];
    return 0;
}

void alm_out_del(almacen_t *a, alm_out_t *o)
{
    memset(o, 0, sizeof(*o));
    alm_out_save(a);
}

int alm_payload(const alm_msg_t *m, const uint8_t **p, size_t *len)
{
    pb_in_t in = {m->data, m->data + m->len, 0};
    pb_field_t f;
    while (pb_next(&in, &f))
        if (f.field == 2 && f.wire == 2) {
            *p = f.data;
            *len = f.len;
            return 1;
        }
    return 0;
}
