/* API de cliente de Meshtastic sobre el núcleo MeshCore (mc.h): para que las apps de Meshtastic usen una
 * red MeshCore. GPL-3.0-or-later.
 *
 * Es la traducción de docs/MESHCORE.md, decisión 2: la app cree hablar con un nodo Meshtastic. Mismos mensajes que
 * nucleo/src/api_mt.c (ToRadio / FromRadio de Meshtastic 2.8.4, marco de StreamAPI por TCP), pero por debajo va
 * MeshCore. La versión de firmware termina en ".meshcore" para que la app sepa qué red es (TipoNodo).
 *
 * Traducción:
 *   - Contactos de MeshCore -> NodeInfo; el número de nodo son los 4 primeros bytes de la clave pública (como mcd).
 *   - Texto a todos (canal N) <-> GRP_TXT en el canal N de MeshCore ("nombre: texto": se quita el nombre al entregar).
 *     MeshCore no dice quién manda un mensaje de canal: si un contacto se llama así es él; si no, un "nodo de nombre"
 *     con número 0x4D...... ('M') sacado del nombre (y su NodeInfo, para que la app muestre el nombre).
 *   - Texto directo <-> TXT_MSG (siempre con ACK de MeshCore).
 *   - PRIVATE_APP (toques, dibujos) y WAYPOINT a todos <-> GRP_DATA (tipos 0xFF7A y 0xFF08, rango de pruebas).
 *     GRP_DATA no dice quién lo manda: nuestros datos llevan delante los 4 bytes del número del remitente
 *     (big-endian; sin firma, como el nombre en los textos de canal). Lo mismo hace mcd con send_toque.
 *   - Posición que la app manda a su nodo -> posición del anuncio (no se manda sola: orden advert de mcd).
 *   - Confirmaciones: ACK de MeshCore -> Routing del destinatario; repetición oída (canal) -> ACK implícito.
 *     Un mensaje de canal sin repetición oída se da por enviado (sin error), no por fallido: en MeshCore los clientes
 *     no repiten, así que sin repetidor nunca hay repetición aunque haya llegado (la app de MeshCore tampoco confirma).
 */
#ifndef API_MC_MT_H
#define API_MC_MT_H
#include "mc.h"

#define MCMT_MAX 512
#define MCMT_FW_VERSION "2.8.4.meshcore"
#define MCMT_PIO_ENV "meshcore-host"
#define MCMT_MAP 16
#define MCMT_DATA_PRIVATE 0xFF7A   /* PRIVATE_APP (256): toques y dibujos de las apps */
#define MCMT_DATA_WAYPOINT 0xFF08  /* WAYPOINT_APP (8) */

typedef struct {
    mc_t *n;
    void (*send)(void *user, const uint8_t *msg, size_t len);   /* un FromRadio, sin marco */
    uint32_t (*unix_time)(void *user);
    void (*changed)(void *user);   /* la app ha cambiado nombre o canales: el host lo guarda si quiere */
    void *user;
    uint32_t fr_id;
    uint8_t ready, closed;
    struct { uint32_t mc_id, app_id; uint8_t ch, bcast, used; } map[MCMT_MAP];   /* id de MeshCore -> id de la app */
    uint8_t map_pos;
} mcmt_t;

void mcmt_init(mcmt_t *a, mc_t *n, void (*send)(void *, const uint8_t *, size_t), uint32_t (*unix_time)(void *),
               void *user);
void mcmt_toradio(mcmt_t *a, const uint8_t *msg, size_t len);
void mcmt_event(mcmt_t *a, const mc_event_t *ev);
/* GRP_DATA de las apps: [número del remitente, 4 bytes big-endian] [carga de PRIVATE_APP o WAYPOINT] */
#define MCMT_DATA_HDR 4
size_t mcmt_data_wrap(uint32_t from, const uint8_t *payload, size_t len, uint8_t *out);   /* out: len + 4 */
/* Devuelve el remitente (0 si es demasiado corto) y deja en *payload / *len la carga. */
uint32_t mcmt_data_unwrap(const uint8_t *in, size_t in_len, const uint8_t **payload, size_t *len);
/* Número de nodo para la app de un mensaje de canal ("nombre: texto"): contacto con ese nombre o "nodo de nombre". */
uint32_t mcmt_sender_num(const mc_t *n, const char *text, const char **body, char *name, size_t cap);

typedef struct {
    uint8_t buf[MCMT_MAX];
    size_t n;
    uint16_t need;
    uint8_t st;
} mcmt_stream_t;
void mcmt_stream_init(mcmt_stream_t *s);
int mcmt_stream_push(mcmt_stream_t *s, uint8_t b, const uint8_t **msg, size_t *len);
size_t mcmt_stream_frame(const uint8_t *msg, size_t len, uint8_t *out);
#endif
