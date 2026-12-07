/* API de cliente de Meshtastic sobre el núcleo: lo que hace falta para que las apps oficiales de Meshtastic
 * (Android, iOS, web, CLI de Python) usen este nodo como si fuera un nodo Meshtastic normal. GPL-3.0-or-later.
 *
 * Mensajes: protobufs ToRadio (app -> nodo) y FromRadio (nodo -> app), los de meshtastic/mesh.proto 2.8.4.
 * Este módulo no sabe nada del transporte: recibe un ToRadio entero y entrega cada FromRadio entero.
 *   - TCP (puerto 4403) y serie: cada mensaje va con el marco de StreamAPI (mtapi_stream_*).
 *   - Bluetooth LE: cada mensaje es una escritura / lectura de una característica (sin marco).
 * Referencia: src/mesh/PhoneAPI.cpp, MeshService.cpp y StreamAPI.cpp del firmware de Meshtastic 2.8.4.
 */
#ifndef API_MT_H
#define API_MT_H
#include "nucleo.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MTAPI_MAX 512                       /* MAX_TO_FROM_RADIO_SIZE */
#define MTAPI_FW_VERSION "2.8.4.nodo"       /* versión de protocolo compatible + quién somos */
#define MTAPI_PIO_ENV "nodo-host"

typedef struct {
    nucleo_t *n;
    void (*send)(void *user, const uint8_t *msg, size_t len);  /* un FromRadio, sin marco */
    uint32_t (*unix_time)(void *user);                         /* segundos desde 1970 (0 si no se sabe) */
    void *user;
    uint32_t fr_id;
    uint8_t ready;      /* la app ya ha pedido la configuración: desde ahora recibe los paquetes */
    uint8_t closed;     /* la app ha mandado disconnect */
    /* Administración del propio nodo (AdminMessage desde la app) */
    void (*changed)(void *user);   /* la configuración ha cambiado: el host la guarda (nucleo_config_save) */
    uint8_t editing, dirty;        /* begin_edit_settings / commit_edit_settings */
    uint8_t passkey[8], has_passkey;
} mtapi_t;

void mtapi_init(mtapi_t *a, nucleo_t *n, void (*send)(void *, const uint8_t *, size_t), uint32_t (*unix_time)(void *),
                void *user);
/* Aviso cuando la app cambia la configuración del nodo (nombre, radio, rol, canales) para que el host la guarde.
 * Con begin/commit_edit_settings se avisa una sola vez, al confirmar. */
void mtapi_on_config_change(mtapi_t *a, void (*changed)(void *user));
/* Un ToRadio completo que llega de la app. */
void mtapi_toradio(mtapi_t *a, const uint8_t *msg, size_t len);
/* Pasarle TODOS los eventos del núcleo: reenvía a la app lo que le toca. */
void mtapi_event(mtapi_t *a, const nucleo_event_t *ev);
/* Entrega a la app un mensaje guardado por el host (historial: lo que llegó mientras no estaba conectada). */
void mtapi_replay(mtapi_t *a, uint32_t from, uint32_t to, uint32_t id, uint8_t channel, uint8_t pki, uint32_t rx_time,
                  int16_t rssi, float snr, uint8_t hop_start, uint8_t hop_limit, const uint8_t *data, size_t len);
/* Confirmación (o error) de un envío de la app que llega por otro camino: p. ej. un directo que el host reenvió más
 * tarde con otro id. from = quien confirma (el destinatario: la app lo muestra como entregado). */
void mtapi_routing(mtapi_t *a, uint32_t from, uint32_t request_id, uint8_t error, uint8_t channel);

/* Marco de StreamAPI (TCP y serie): 0x94 0xC3, longitud big-endian de 16 bits, mensaje. */
typedef struct {
    uint8_t buf[MTAPI_MAX];
    size_t n;
    uint16_t need;
    uint8_t st;
} mtapi_stream_t;
void mtapi_stream_init(mtapi_stream_t *s);
/* Devuelve 1 cuando con este byte se completa un mensaje (en *msg, *len). Los bytes fuera de marco se ignoran. */
int mtapi_stream_push(mtapi_stream_t *s, uint8_t b, const uint8_t **msg, size_t *len);
/* Escribe el marco + mensaje en out (len + 4 bytes). Devuelve los bytes escritos. */
size_t mtapi_stream_frame(const uint8_t *msg, size_t len, uint8_t *out);

#ifdef __cplusplus
}
#endif
#endif
