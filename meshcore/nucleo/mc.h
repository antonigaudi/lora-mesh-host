/* NÚCLEO compatible con MeshCore sobre nuestro módem tonto (firmware/modem). GPL-3.0-or-later.
 * Igual que el núcleo de Meshtastic (nucleo/include/nucleo.h): C99 portable, sin memoria dinámica ni hilos; el que lo
 * usa pone la E/S (mc_io_t) y lo alimenta con los bytes del módem (mc_feed) y con mc_tick cada 100 ms como mucho.
 * Compatible por aire con MeshCore v1.19.0 (verificado contra su código, ver ../../docs/MESHCORE.md):
 *   - paquete: cabecera | [códigos de transporte] | path_len | camino | carga; hashes de camino de 1 byte al enviar
 *     (se aceptan de 1 a 3 al recibir y al repetir),
 *   - anuncios firmados (Ed25519), contactos, canales (Public y "#nombre") con texto y datos,
 *   - directos (TXT_MSG) con ACK, camino de vuelta (PATH) y envío en directo por el camino aprendido,
 *   - duplicados por SHA-256(tipo | carga), retransmisión como repetidor (inundación y directo) con el retardo de
 *     MeshCore.
 * Lo que este núcleo añade (no existe en MeshCore): reintentos de los directos (en MeshCore los hace la app) y
 * "ACK implícito" en los mensajes de canal (oír a un repetidor reenviar el nuestro), para dar a las apps el mismo
 * aviso de entrega que el núcleo de Meshtastic.
 * Pendiente: TRACE, peticiones (REQ/RESPONSE, ANON_REQ: entrar en repetidores y salas), regiones, MULTIPART.
 */
#ifndef MC_H
#define MC_H
#include <stddef.h>
#include <stdint.h>
#include "modem_proto.h"
#include "mc_cripto.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MC_MAX_CONTACTS
#define MC_MAX_CONTACTS 100
#endif
#define MC_MAX_CHANNELS 8
#define MC_SEEN 160           /* MAX_PACKET_HASHES de MeshCore */
#define MC_TXQ 16             /* paquetes esperando su turno (con prioridad y retardo) */
#define MC_RELIABLE 8         /* envíos propios esperando confirmación */
#define MC_MAX_PATH 64
#define MC_MAX_PAYLOAD 184
#define MC_MAX_TEXT 160       /* MAX_TEXT_LEN (en los de canal, "nombre: " incluido) */
#define MC_NAME 32
#define MC_PATH_UNKNOWN 0xFF  /* OUT_PATH_UNKNOWN: sin camino, se manda por inundación */

/* Tipos de carga y de ruta (src/Packet.h) */
enum {
    MC_PT_REQ = 0, MC_PT_RESPONSE = 1, MC_PT_TXT_MSG = 2, MC_PT_ACK = 3, MC_PT_ADVERT = 4, MC_PT_GRP_TXT = 5,
    MC_PT_GRP_DATA = 6, MC_PT_ANON_REQ = 7, MC_PT_PATH = 8, MC_PT_TRACE = 9, MC_PT_MULTIPART = 10,
    MC_PT_CONTROL = 11, MC_PT_RAW_CUSTOM = 15
};
enum { MC_RT_TRANSPORT_FLOOD = 0, MC_RT_FLOOD = 1, MC_RT_DIRECT = 2, MC_RT_TRANSPORT_DIRECT = 3 };
/* Tipo de nodo en los anuncios (AdvertDataHelpers.h) */
enum { MC_ADV_NONE = 0, MC_ADV_CHAT = 1, MC_ADV_REPEATER = 2, MC_ADV_ROOM = 3, MC_ADV_SENSOR = 4 };
typedef enum { MC_ROLE_CLIENT = 0, MC_ROLE_REPEATER = 1 } mc_role_t;   /* el cliente no retransmite, como MeshCore */

/* Errores de los envíos: los mismos números que Routing.Error de Meshtastic, para que las apps no noten diferencia */
enum { MC_ACK_OK = 0, MC_ERR_NO_ROUTE = 3, MC_ERR_MAX_RETRANSMIT = 5, MC_ERR_NO_CHANNEL = 6, MC_ERR_TOO_LARGE = 7,
       MC_ERR_DUTY_CYCLE = 9, MC_ERR_UNKNOWN_CONTACT = 35, MC_ERR_QUEUE_FULL = 32 };

typedef enum {
    MC_EV_READY,        /* módem configurado y escuchando */
    MC_EV_MODEM_ERROR,  /* el módem rechazó la configuración (u.text) */
    MC_EV_ADVERT,       /* anuncio válido de un nodo (u.advert); también los que no se guardan como contacto */
    MC_EV_TEXT,         /* texto directo o de canal (pkt + u.text) */
    MC_EV_DATA,         /* datos de canal GRP_DATA (pkt + u.data) */
    MC_EV_PATH,         /* camino nuevo hacia un contacto (u.path) */
    MC_EV_ACK,          /* confirmación o fallo de un envío propio (u.ack) */
    MC_EV_PACKET,       /* cualquier paquete oído (pkt; descifrado o no) */
    MC_EV_TX_RESULT,    /* resultado del módem para un envío propio (u.tx) */
    MC_EV_STATUS,       /* estado del módem (u.status) */
    MC_EV_LOG,          /* u.text */
} mc_ev_type_t;

/* Lo común de un paquete recibido */
typedef struct {
    uint8_t route, type;       /* MC_RT_*, MC_PT_* */
    uint8_t hops;              /* saltos recorridos (inundación); 0xFF si llegó en directo */
    uint8_t path_len;          /* el byte tal cual (tamaño de hash y número de saltos) */
    const uint8_t *path;
    int16_t rssi;
    float snr;
    uint8_t hash[8];           /* hash del paquete (duplicados); los 4 primeros sirven de "id" para las apps */
    int contact;               /* remitente (índice de contacto) en directos; -1 si no */
    int channel;               /* canal (índice local) en mensajes de canal; -1 si no */
    uint32_t sender_time;      /* hora que pone el remitente (unix) */
    const uint8_t *raw;        /* el paquete entero, como llegó */
    uint8_t raw_len;
} mc_pkt_t;

typedef struct {
    uint8_t pub[MC_PUB_KEY];
    char name[MC_NAME];
    uint8_t type;              /* MC_ADV_* */
    uint8_t flags;             /* bit 0: favorito (no se sobrescribe cuando la tabla se llena) */
    uint8_t out_path_len;      /* MC_PATH_UNKNOWN = inundación */
    uint8_t out_path[MC_MAX_PATH];
    uint32_t last_advert;      /* hora (unix) del último anuncio: contra repeticiones */
    int32_t lat, lon;          /* grados × 1e6 (0, 0 = sin posición) */
    uint32_t lastmod;          /* hora (unix) del último cambio */
    uint32_t heard_ms;         /* última vez que se le oyó (reloj del núcleo) */
    float snr;
    int16_t rssi;
    uint8_t hops;              /* saltos del último anuncio (0xFF si no se sabe) */
    uint8_t used;
    uint8_t shared[MC_SECRET], has_shared;
} mc_contact_t;

typedef struct {
    char name[MC_NAME];
    uint8_t secret[MC_SECRET]; /* 16 o 32 bytes de clave, el resto a cero */
    uint8_t keylen;            /* 16 o 32; 0 = canal libre */
    uint8_t hash;
} mc_channel_t;

typedef struct {
    mc_ev_type_t type;
    mc_pkt_t pkt;              /* TEXT, DATA, PACKET, ADVERT */
    union {
        const char *text;      /* TEXT (en los de canal, "nombre: mensaje" tal cual), LOG, MODEM_ERROR */
        struct { uint16_t type; const uint8_t *data; uint8_t len; } data;
        /* ADVERT: contact = índice (-1 si no se ha guardado: tabla llena); is_new = contacto nuevo */
        struct { int contact; uint8_t is_new; const mc_contact_t *c; } advert;
        struct { int contact; } path;
        /* ACK: id = el que devolvió mc_send_*; error = MC_ACK_OK o MC_ERR_*; implicit = 1 si es haber oído a otro
         * reenviar nuestro mensaje de canal; rtt_ms = tiempo hasta la confirmación */
        struct { uint32_t id; uint8_t error, implicit; uint32_t rtt_ms; int contact; } ack;
        struct { uint32_t id; uint8_t status; uint16_t toa_ms; } tx;
        mp_status_t status;
        struct { uint32_t my_id; uint8_t board, chip; int8_t power; uint32_t freq_hz; } ready;
    } u;
} mc_event_t;

typedef struct {
    void (*write)(void *user, const uint8_t *buf, size_t len);   /* bytes hacia el módem */
    uint32_t (*now_ms)(void *user);
    uint32_t (*unix_time)(void *user);                           /* segundos desde 1970; 0 si no se sabe */
    uint32_t (*random32)(void *user);
    void (*event)(void *user, const mc_event_t *ev);
    void *user;
} mc_io_t;

typedef struct {
    mc_io_t io;
    mp_reader_t rd;
    uint8_t seq;
    /* configuración */
    uint32_t freq_hz, bw_hz;
    uint8_t sf, cr;
    int8_t power_dbm;
    mc_role_t role;
    char name[MC_NAME];
    int32_t lat, lon;          /* posición propia en el anuncio (× 1e6); has_pos = 0: sin posición */
    uint8_t has_pos;
    uint32_t advert_interval_s;/* anuncio por inundación cada tanto (0 = sólo al arrancar) */
    uint8_t flood_max;         /* saltos máximos al repetir (64; 8 los anuncios) */
    uint8_t prv[MC_PRV_KEY], pub[MC_PUB_KEY], has_keys;
    mc_channel_t ch[MC_MAX_CHANNELS];
    /* módem */
    uint8_t modem_ok, configured, board, chip;
    uint16_t slot_ms, preamble;
    uint32_t hello_ms, status_ms, last_frame_ms, advert_ms, advert_due_ms;
    uint8_t advert_pending;
    /* red */
    uint8_t seen[MC_SEEN][8];
    uint16_t seen_pos;
    struct {
        uint8_t used, pri, in_modem, len;
        uint32_t due_ms;
        uint16_t txid;
        uint32_t own_id;       /* != 0: envío propio (para TX_RESULT) */
        uint8_t pkt[MP_MAX_LORA];
    } txq[MC_TXQ];
    uint16_t next_txid;
    struct {
        uint8_t used, kind, tries, attempt, waiting;
        uint32_t id, ack, sent_ms, timeout_ms, sender_time;
        int contact, channel;
        uint8_t hash[8];       /* canal: hash del paquete, para el ACK implícito */
        uint8_t len;
        uint8_t data[MP_MAX_LORA];       /* directo: el texto (se recompone en cada intento) / canal: paquete */
    } rel[MC_RELIABLE];
    struct { uint8_t pub0[4]; uint32_t time; uint32_t texthash; } recent[16];   /* directos ya entregados */
    uint8_t recent_pos;
    mc_contact_t contacts[MC_MAX_CONTACTS];
    uint32_t last_unique;      /* getCurrentTimeUnique */
} mc_t;

/* Ciclo de vida */
void mc_init(mc_t *n, const mc_io_t *io);
void mc_feed(mc_t *n, const uint8_t *buf, size_t len);
void mc_tick(mc_t *n);

/* Configuración. Radio por defecto: EU/UK "narrow" de MeshCore (869,618 MHz, 62,5 kHz, SF8, CR 4/5), 14 dBm. */
void mc_set_radio(mc_t *n, uint32_t freq_hz, uint32_t bw_hz, uint8_t sf, uint8_t cr, int8_t power_dbm);
void mc_set_role(mc_t *n, mc_role_t role);
void mc_set_name(mc_t *n, const char *name);
void mc_set_position(mc_t *n, int32_t lat_e6, int32_t lon_e6, uint8_t has);
/* Clave privada de 64 bytes (formato de MeshCore). El host la crea con mc_ed25519_keypair y la guarda. */
void mc_set_identity(mc_t *n, const uint8_t prv[MC_PRV_KEY]);
/* key de 16 o 32 bytes. El canal 0 es "Public" con la clave de MeshCore si no se cambia. 0 si va bien. */
int mc_set_channel(mc_t *n, uint8_t idx, const char *name, const uint8_t *key, size_t keylen);
int mc_set_hashtag_channel(mc_t *n, uint8_t idx, const char *name);   /* "#caza" */
void mc_clear_channel(mc_t *n, uint8_t idx);

/* Contactos */
const mc_contact_t *mc_contact(const mc_t *n, int idx);
int mc_contact_by_pub(const mc_t *n, const uint8_t *prefix, size_t len);   /* -1 no está, -2 varios */
/* Para que el host vuelva a cargar los contactos guardados (no se comprueba ninguna firma). Devuelve el índice. */
int mc_contact_add(mc_t *n, const uint8_t pub[MC_PUB_KEY], const char *name, uint8_t type, uint32_t last_advert,
                   int32_t lat, int32_t lon, uint8_t out_path_len, const uint8_t *out_path);
int mc_contact_forget(mc_t *n, int idx);
int mc_contact_reset_path(mc_t *n, int idx);
/* Identificador corto para las apps: los 4 primeros bytes de la clave pública (big-endian), "!a1b2c3d4". */
uint32_t mc_short_id(const uint8_t pub[MC_PUB_KEY]);

/* Envíos. Devuelven un id (para el evento ACK) o 0 con *err = MC_ERR_*. */
uint32_t mc_send_text(mc_t *n, int contact, const char *text, uint8_t *err);              /* siempre con ACK */
uint32_t mc_send_channel_text(mc_t *n, uint8_t ch, const char *text, uint8_t want_ack, uint8_t *err);
uint32_t mc_send_channel_data(mc_t *n, uint8_t ch, uint16_t data_type, const uint8_t *data, size_t len,
                              uint8_t want_ack, uint8_t *err);
int mc_send_advert(mc_t *n, uint8_t flood);
void mc_request_status(mc_t *n);
int mc_tx_free(const mc_t *n);

/* Utilidades */
uint32_t mc_time_on_air_ms(const mc_t *n, size_t len);

#ifdef __cplusplus
}
#endif
#endif
