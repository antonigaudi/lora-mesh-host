/* Configuración persistente del nodo: lo que el usuario cambia desde la app. Ver nucleo.h. GPL-3.0-or-later.
 *
 * Formato (protobuf, campos propios; no es un mensaje de Meshtastic):
 *   1 versión (=1)   2 nombre largo   3 nombre corto   4 región   5 preset   6 potencia dBm (int32)
 *   7 rol            8 saltos         9 canal (repetido) { 1 índice, 2 nombre, 3 psk, 4 precisión posición }
 *  10 posición fija { 1 lat, 2 lon (sfixed32, grados x 1e7), 3 altitud }   11 intervalo posición s   12 inteligente
 * Lo que no se entiende se ignora; un valor fuera de rango deja el que había. */
#include "nucleo.h"
#include "pb.h"
#include <string.h>

#define CONFIG_VERSION 1

int nucleo_preset_valid(uint32_t p)
{
    switch (p) {
    case NUCLEO_LONG_FAST: case NUCLEO_LONG_SLOW: case NUCLEO_MEDIUM_SLOW: case NUCLEO_MEDIUM_FAST:
    case NUCLEO_SHORT_SLOW: case NUCLEO_SHORT_FAST: case NUCLEO_LONG_MODERATE: case NUCLEO_SHORT_TURBO:
        return 1;
    default:
        return 0;
    }
}

int nucleo_region_valid(uint32_t r) { return r == NUCLEO_EU_868 || r == NUCLEO_EU_433; }

size_t nucleo_config_save(const nucleo_t *n, uint8_t *buf, size_t cap)
{
    pb_out_t o = {buf, buf + cap, 0};
    pb_varint(&o, 1, CONFIG_VERSION);
    pb_string(&o, 2, n->long_name);
    pb_string(&o, 3, n->short_name);
    pb_varint(&o, 4, n->region);
    pb_varint(&o, 5, n->preset);
    pb_varint(&o, 6, (uint64_t)(int64_t)n->power_dbm);
    pb_varint(&o, 7, n->role);
    pb_varint(&o, 8, n->hop_limit);
    if (n->pos.fixed) {
        uint8_t p[24];
        pb_out_t op = {p, p + sizeof(p), 0};
        pb_fixed32(&op, 1, (uint32_t)n->pos.lat_i);
        pb_fixed32(&op, 2, (uint32_t)n->pos.lon_i);
        pb_varint(&op, 3, (uint64_t)(int64_t)n->pos.alt);
        pb_bytes(&o, 10, p, (size_t)(op.p - p));
    }
    if (n->pos_interval_s)
        pb_varint(&o, 11, n->pos_interval_s);
    if (n->pos_smart)
        pb_varint(&o, 12, 1);
    for (uint8_t i = 0; i < NUCLEO_MAX_CHANNELS; i++) {
        const nucleo_channel_t *c = &n->ch[i];
        if (!c->used)
            continue;
        uint8_t s[64];
        pb_out_t os = {s, s + sizeof(s), 0};
        pb_varint(&os, 1, i);
        pb_string(&os, 2, c->name);
        pb_bytes(&os, 3, c->psk, c->psk_len);
        pb_varint(&os, 4, c->pos_precision);
        if (os.err)
            return 0;
        pb_bytes(&o, 9, s, (size_t)(os.p - s));
    }
    return o.err ? 0 : (size_t)(o.p - buf);
}

static void copy_str(char *dst, size_t cap, const pb_field_t *f)
{
    size_t l = f->len < cap - 1 ? f->len : cap - 1;
    memcpy(dst, f->data, l);
    dst[l] = 0;
}

int nucleo_config_load(nucleo_t *n, const uint8_t *buf, size_t len)
{
    pb_in_t in = {buf, buf + len, 0};
    pb_field_t f;
    uint32_t version = 0, region = n->region, preset = n->preset, role = n->role, hops = n->hop_limit;
    int32_t power = n->power_dbm;
    char ln[sizeof(n->long_name)], sn[sizeof(n->short_name)];
    strcpy(ln, n->long_name);
    strcpy(sn, n->short_name);
    /* primera pasada: todo menos los canales (la radio antes que los canales: el nombre del canal 0 depende del preset) */
    while (pb_next(&in, &f)) {
        switch (f.field) {
        case 1: if (f.wire == 0) version = (uint32_t)f.v; break;
        case 2: if (f.wire == 2) copy_str(ln, sizeof(ln), &f); break;
        case 3: if (f.wire == 2) copy_str(sn, sizeof(sn), &f); break;
        case 4: if (f.wire == 0 && nucleo_region_valid((uint32_t)f.v)) region = (uint32_t)f.v; break;
        case 5: if (f.wire == 0 && nucleo_preset_valid((uint32_t)f.v)) preset = (uint32_t)f.v; break;
        case 6: if (f.wire == 0) power = (int32_t)(int64_t)f.v; break;
        case 7: if (f.wire == 0 && f.v <= NUCLEO_ROLE_ROUTER) role = (uint32_t)f.v; break;
        case 8: if (f.wire == 0 && f.v >= 1 && f.v <= 7) hops = (uint32_t)f.v; break;
        case 10:
            if (f.wire == 2) {
                pb_in_t c = {f.data, f.data + f.len, 0};
                pb_field_t g;
                int32_t lat = 0, lon = 0, alt = 0;
                while (pb_next(&c, &g)) {
                    if (g.field == 1 && g.wire == 5) lat = (int32_t)(uint32_t)g.v;
                    else if (g.field == 2 && g.wire == 5) lon = (int32_t)(uint32_t)g.v;
                    else if (g.field == 3 && g.wire == 0) alt = (int32_t)(int64_t)g.v;
                }
                if (!c.err)
                    nucleo_set_position(n, lat, lon, alt, 0, 1);
            }
            break;
        case 11: if (f.wire == 0) n->pos_interval_s = (uint32_t)f.v; break;
        case 12: if (f.wire == 0) n->pos_smart = f.v != 0; break;
        default: break;
        }
    }
    if (in.err || version != CONFIG_VERSION)
        return -1;
    if (power < 1 || power > 30)
        power = n->power_dbm;
    nucleo_set_owner(n, ln, sn);
    nucleo_set_role(n, (nucleo_role_t)role, (uint8_t)hops);
    nucleo_set_radio(n, (nucleo_region_t)region, (nucleo_preset_t)preset, (int8_t)power);
    /* segunda pasada: canales. Los secundarios que no estén guardados se quitan. */
    for (uint8_t i = 1; i < NUCLEO_MAX_CHANNELS; i++)
        nucleo_disable_channel(n, i);
    in = (pb_in_t){buf, buf + len, 0};
    while (pb_next(&in, &f)) {
        if (f.field != 9 || f.wire != 2)
            continue;
        pb_in_t c = {f.data, f.data + f.len, 0};
        pb_field_t g;
        uint32_t idx = 0xFF;
        char name[sizeof(n->ch[0].name)] = "";
        const uint8_t *psk = 0;
        size_t psk_len = 0;
        int prec = -1;   /* sin el campo (configuración antigua): lo de por defecto según la clave */
        while (pb_next(&c, &g)) {
            if (g.field == 1 && g.wire == 0) idx = (uint32_t)g.v;
            else if (g.field == 4 && g.wire == 0 && g.v <= 32) prec = (int)g.v;
            else if (g.field == 2 && g.wire == 2) copy_str(name, sizeof(name), &g);
            else if (g.field == 3 && g.wire == 2) { psk = g.data; psk_len = g.len; }
        }
        if (c.err || idx >= NUCLEO_MAX_CHANNELS)
            continue;
        if (nucleo_set_channel(n, (uint8_t)idx, name, psk ? psk : (const uint8_t *)"", psk_len) == 0 && prec >= 0)
            nucleo_set_channel_precision(n, (uint8_t)idx, (uint8_t)prec);
    }
    return 0;
}
