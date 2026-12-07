/* Almacén del servicio: historial de mensajes y bandeja de salida (directos pendientes). GPL-3.0-or-later.
 *
 * Ficheros en la carpeta de estado (por defecto ~/.local/state/nodo/):
 *   historial  una línea por mensaje (texto, puntos, mensajes de caza), sólo se añade; se compacta al arrancar
 *   pendientes directos sin confirmar, reescrito en cada cambio
 *   estado     hasta dónde se ha entregado el historial a las apps de Meshtastic
 * Sin dependencias (ni SQLite): en memoria se guardan los últimos ALM_RING mensajes, que es lo que se consulta.
 */
#ifndef ALMACEN_H
#define ALMACEN_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define ALM_DATA 240      /* el protobuf Data entero, en claro */
#define ALM_RING 4000
#define ALM_OUTBOX 64

typedef struct {
    uint32_t seq, t, from, to, id;
    uint16_t port;
    uint8_t ch, pki, tx, hop_start, hop_limit, len;
    int16_t rssi;
    float snr;
    uint8_t data[ALM_DATA];
} alm_msg_t;

/* Directo pendiente de confirmar. orig_id = el id con el que lo mandó la app; cur_id = el del último intento. */
typedef struct {
    uint8_t used, in_flight, ch, tries, len;
    uint32_t to, orig_id, cur_id, t_created, t_last;
    uint8_t data[ALM_DATA];
} alm_out_t;

typedef struct {
    char dir[480];
    FILE *log;
    alm_msg_t *ring;
    size_t n, head;          /* head = posición del más antiguo */
    uint32_t next_seq, app_seq, lines;
    alm_out_t out[ALM_OUTBOX];
} almacen_t;

/* dir = 0: sólo en memoria. Devuelve 0 si va bien. */
int alm_open(almacen_t *a, const char *dir);
const alm_msg_t *alm_add(almacen_t *a, const alm_msg_t *m);   /* pone seq y, si falta, t */
size_t alm_count(const almacen_t *a);
const alm_msg_t *alm_get(const almacen_t *a, size_t i);        /* 0 = el más antiguo */
void alm_set_app_seq(almacen_t *a, uint32_t seq);

alm_out_t *alm_out_add(almacen_t *a, uint32_t to, uint32_t id, uint8_t ch, const uint8_t *data, size_t len, uint32_t t);
alm_out_t *alm_out_by_id(almacen_t *a, uint32_t cur_id);
void alm_out_del(almacen_t *a, alm_out_t *o);
void alm_out_save(almacen_t *a);

/* Data { portnum = 1, payload = 2 }: carga útil del Data guardado */
int alm_payload(const alm_msg_t *m, const uint8_t **p, size_t *len);
#endif
