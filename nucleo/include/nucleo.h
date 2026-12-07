/* NÚCLEO del nodo LoRa: protocolo Meshtastic en el host, hablando con un módem tonto (firmware/modem).
 * C99 portable: sin memoria dinámica, sin hilos y sin depender del sistema. El que lo usa pone la E/S (io).
 * Corre igual en el servicio de Linux, en un móvil (capa nativa) o en un microcontrolador junto al módem.
 * Compatible por aire con Meshtastic 2.8.4 (verificado contra su código): cabecera de 16 bytes, AES-CTR de canal,
 * retransmisión por inundación con ventana de contienda según SNR.
 * Pendiente: mensajes directos con clave pública (PKI), ACK/reintentos, canales AEAD, telemetría.
 * GPL-3.0-or-later. */
#ifndef NUCLEO_H
#define NUCLEO_H
#include <stdint.h>
#include <stddef.h>
#include "modem_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NUCLEO_BROADCAST 0xFFFFFFFFu
#define NUCLEO_MAX_CHANNELS 8
#define NUCLEO_MAX_NODES 64
#define NUCLEO_SEEN 128
#define NUCLEO_PENDING 8
#define NUCLEO_RELIABLE 8     /* envíos propios con want_ack esperando confirmación */

typedef enum { NUCLEO_EU_868 = 3, NUCLEO_EU_433 = 2 } nucleo_region_t;   /* valores de RegionCode de Meshtastic */
typedef enum {                                                            /* valores de ModemPreset de Meshtastic */
    NUCLEO_LONG_FAST = 0, NUCLEO_LONG_SLOW = 1, NUCLEO_MEDIUM_SLOW = 3, NUCLEO_MEDIUM_FAST = 4,
    NUCLEO_SHORT_SLOW = 5, NUCLEO_SHORT_FAST = 6, NUCLEO_LONG_MODERATE = 7, NUCLEO_SHORT_TURBO = 8
} nucleo_preset_t;
typedef enum { NUCLEO_ROLE_CLIENT = 0, NUCLEO_ROLE_CLIENT_MUTE = 1, NUCLEO_ROLE_ROUTER = 2 } nucleo_role_t;

enum { PORT_TEXT = 1, PORT_POSITION = 3, PORT_NODEINFO = 4, PORT_ROUTING = 5, PORT_ADMIN = 6, PORT_TELEMETRY = 67 };
/* Routing.Error de Meshtastic (los que usa el núcleo) */
enum { NUCLEO_ACK_OK = 0, NUCLEO_ERR_NO_INTERFACE = 4, NUCLEO_ERR_MAX_RETRANSMIT = 5, NUCLEO_ERR_NO_CHANNEL = 6,
       NUCLEO_ERR_TOO_LARGE = 7, NUCLEO_ERR_DUTY_CYCLE = 9, NUCLEO_ERR_PKI_FAILED = 34,
       NUCLEO_ERR_PKI_UNKNOWN_PUBKEY = 35, NUCLEO_ERR_PKI_SEND_FAIL_PUBLIC_KEY = 39 };

typedef enum {
    NUCLEO_EV_READY,      /* módem configurado y escuchando: my_num, info */
    NUCLEO_EV_MODEM_ERROR,/* el módem rechazó la configuración (texto) */
    NUCLEO_EV_TEXT,       /* mensaje de texto */
    NUCLEO_EV_NODEINFO,   /* un nodo se ha presentado */
    NUCLEO_EV_POSITION,   /* posición de un nodo */
    NUCLEO_EV_PACKET,     /* cualquier paquete oído (también los que no se pueden descifrar) */
    NUCLEO_EV_TX_RESULT,  /* resultado de un envío propio */
    NUCLEO_EV_STATUS,     /* estado del módem */
    NUCLEO_EV_ACK,        /* confirmación (o fallo) de un envío propio con want_ack: u.ack */
    NUCLEO_EV_LOG,
    /* un envío propio de datos (de cualquier app): pkt con el Data en claro. u.sent.err != 0 = no se ha podido
     * mandar (p. ej. NUCLEO_ERR_PKI_SEND_FAIL_PUBLIC_KEY); el host puede guardarlo y reintentar más tarde. */
    NUCLEO_EV_SENT,
} nucleo_ev_type_t;

typedef struct {
    uint32_t from, to, id;
    uint8_t channel;       /* índice local del canal; 0xFF si no se ha podido descifrar */
    uint8_t pki;           /* 1 = llegó cifrado con clave pública (mensaje directo de extremo a extremo) */
    uint8_t hop_limit, hop_start;
    uint8_t want_ack, relay_node, next_hop;
    uint16_t portnum;      /* 0 si no se ha podido descifrar */
    int16_t rssi;
    float snr;
    uint8_t len;
    const uint8_t *payload;  /* carga de la aplicación ya descifrada (Data.payload) */
    const uint8_t *data;     /* el protobuf Data entero, descifrado (para reenviarlo tal cual a una app) */
    uint8_t data_len;
    uint8_t want_response;
    uint32_t request_id, reply_id;
} nucleo_pkt_t;

typedef struct {
    nucleo_ev_type_t type;
    nucleo_pkt_t pkt;                      /* TEXT, NODEINFO, POSITION, PACKET */
    union {
        struct { uint32_t my_num; uint8_t board, chip; int8_t power; uint16_t slot_ms; uint32_t freq_hz; } ready;
        /* NODEINFO. key_mismatch = 1: trae una clave pública distinta de la que ya conocíamos; como el firmware,
         * no se actualiza el nodo (puede ser una suplantación o un nodo reinstalado: nucleo_forget_node). */
        struct {
            char id[12], long_name[40], short_name[5];
            uint16_t hw_model;
            uint8_t public_key[32], has_key, key_mismatch;
        } node;
        struct { int32_t lat_i, lon_i, alt; uint32_t time; uint8_t has_latlon; } pos;
        struct { uint32_t id; uint8_t status; uint16_t toa_ms; } tx;
        mp_status_t status;
        /* ACK: request_id = id del paquete confirmado; error = Routing.Error (0 = entregado);
         * from = quien confirma; local = 1 si lo genera el núcleo (ACK implícito o fallo), 0 si es un ACK
         * recibido por radio (que además llega como paquete ROUTING normal). */
        struct { uint32_t request_id, from; uint8_t error, local, channel; } ack;
        struct { uint8_t err; } sent;
        const char *text;                  /* TEXT (terminado en 0), LOG, MODEM_ERROR */
    } u;
} nucleo_event_t;

typedef struct {
    void (*write)(void *user, const uint8_t *buf, size_t len);   /* bytes hacia el módem */
    uint32_t (*now_ms)(void *user);
    uint32_t (*random32)(void *user);
    void (*event)(void *user, const nucleo_event_t *ev);
    void *user;
} nucleo_io_t;

typedef struct {
    char name[12];
    uint8_t key[32];
    uint8_t keylen;        /* 0 = sin cifrar, 16 o 32 */
    uint8_t psk[32];       /* la clave tal como se configuró (1 byte = clave corta), para enseñarla a las apps */
    uint8_t psk_len;
    uint8_t hash;
    uint8_t used;
    /* bits de precisión de la posición propia en este canal (ModuleSettings.position_precision de Meshtastic):
     * 0 = no se manda posición por él, 32 = exacta, 13 = ~3 km (lo de por defecto en canales con clave pública) */
    uint8_t pos_precision;
} nucleo_channel_t;

typedef struct {
    uint32_t num, last_heard_ms;
    char long_name[40], short_name[5];
    float snr;
    uint8_t used;
    uint8_t has_user, has_pos;
    uint8_t hops_away;     /* 0xFF = desconocido */
    uint8_t channel;       /* canal por el que se le oyó por última vez */
    uint16_t hw_model;
    int32_t lat_i, lon_i, alt;
    uint32_t pos_time;
    uint8_t public_key[32], has_key;   /* la primera clave pública que se le oye (no se cambia sola) */
    uint8_t shared[32], has_shared;    /* clave compartida con él (SHA-256 de X25519), calculada una vez */
} nucleo_node_t;

typedef struct {
    nucleo_io_t io;
    mp_reader_t rd;
    uint8_t seq;
    /* configuración */
    nucleo_region_t region;
    nucleo_preset_t preset;
    nucleo_role_t role;
    uint8_t hop_limit;
    int8_t power_dbm;
    char long_name[40], short_name[5];
    nucleo_channel_t ch[NUCLEO_MAX_CHANNELS];
    uint8_t priv_key[32], pub_key[32], has_keys;   /* claves propias para PKI (Curve25519) */
    /* estado del módem */
    uint8_t modem_ok, configured, board, chip;
    uint8_t mac[6];
    uint32_t my_num, freq_hz, bw_hz;
    uint8_t sf, cr;
    uint16_t slot_ms;
    uint32_t hello_ms, nodeinfo_ms, status_ms, last_frame_ms;
    /* red */
    struct { uint32_t from, id, t; } seen[NUCLEO_SEEN];
    uint16_t seen_pos;
    struct { uint16_t txid; uint32_t from, id; uint8_t used, own; } pend[NUCLEO_PENDING];
    uint16_t next_txid;
    struct {
        uint32_t id, to, next_ms;
        uint16_t txid;
        uint8_t used, tries, ch, len, waiting;   /* waiting: falta el TX_RESULT de este intento */
        uint8_t pkt[MP_MAX_LORA];
    } rel[NUCLEO_RELIABLE];
    uint32_t nodeinfo_reply_ms;
    uint32_t next_pkt_id;
    nucleo_node_t nodes[NUCLEO_MAX_NODES];
    uint32_t util_ms[6];   /* tiempo de aire oído (RX + TX) por bloques de 10 s, para la ocupación del canal */
    uint32_t util_block;
    /* posición propia: fija (repetidor, refugio) o la que comparte el host (GPS del móvil) */
    struct { int32_t lat_i, lon_i, alt; uint32_t time; uint8_t has, fixed; } pos;
    uint32_t pos_interval_s;   /* cada cuánto se reparte (0 = 900 s, como Meshtastic) */
    uint8_t pos_smart;         /* además, en cuanto se mueve 100 m (como mucho cada 30 s) */
    uint8_t pos_sent;          /* ya se ha repartido alguna vez la posición actual */
    uint32_t pos_sent_ms;
    int32_t pos_sent_lat, pos_sent_lon;
} nucleo_t;

/* Ciclo de vida */
void nucleo_init(nucleo_t *n, const nucleo_io_t *io);
void nucleo_feed(nucleo_t *n, const uint8_t *buf, size_t len);   /* bytes que llegan del módem */
void nucleo_tick(nucleo_t *n);                                   /* llamar al menos cada 100 ms */

/* Configuración (antes o después de conectar; si cambia la radio, se reconfigura el módem) */
void nucleo_set_radio(nucleo_t *n, nucleo_region_t region, nucleo_preset_t preset, int8_t power_dbm);
void nucleo_set_role(nucleo_t *n, nucleo_role_t role, uint8_t hop_limit);
void nucleo_set_owner(nucleo_t *n, const char *long_name, const char *short_name);
/* psk: 0 bytes = sin cifrar, 1 byte = clave corta de Meshtastic (1 = la de por defecto), 16 o 32 bytes = AES.
 * name "" en el canal 0 = el nombre del preset ("LongFast"), como Meshtastic. Devuelve 0 si va bien. */
int nucleo_set_channel(nucleo_t *n, uint8_t idx, const char *name, const uint8_t *psk, size_t psk_len);
/* Clave privada Curve25519 del nodo (32 bytes aleatorios; el host la genera y la guarda). Se calcula la pública.
 * Con claves, los mensajes directos van cifrados con clave pública, como Meshtastic desde la 2.5: a un nodo del que
 * no se conoce la clave no se le puede mandar un directo (NUCLEO_ERR_PKI_SEND_FAIL_PUBLIC_KEY). */
void nucleo_set_private_key(nucleo_t *n, const uint8_t priv[32]);
/* Olvida un nodo (también su clave pública), por ejemplo si se ha reinstalado y tiene claves nuevas. */
int nucleo_forget_node(nucleo_t *n, uint32_t num);
/* Desactiva un canal secundario (idx 1..7; el 0 no se puede desactivar). Devuelve 0 si va bien. */
int nucleo_disable_channel(nucleo_t *n, uint8_t idx);

/* Configuración que el usuario cambia desde la app (nombre, radio, rol, saltos, canales), para que el host la guarde
 * y la vuelva a cargar al arrancar. Formato propio en protobuf (src/config.c), con versión.
 * save: devuelve los bytes escritos (0 si no cabe). load: aplica lo que haya; 0 si va bien, -1 si no es válido. */
#define NUCLEO_CONFIG_MAX 640
size_t nucleo_config_save(const nucleo_t *n, uint8_t *buf, size_t cap);
int nucleo_config_load(nucleo_t *n, const uint8_t *buf, size_t len);
/* ¿Es un preset / región que el núcleo sabe usar? (valores de Meshtastic) */
int nucleo_preset_valid(uint32_t p);
int nucleo_region_valid(uint32_t r);

/* Envíos. Devuelven el id del paquete (0 si no se puede: sin módem, canal inválido, texto largo). */
uint32_t nucleo_send_text(nucleo_t *n, uint32_t to, uint8_t channel, const char *text, uint8_t want_ack);
/* Mensaje de un toque (toque.h) en PRIVATE_APP. reply_id: el mensaje al que contesta (0 = ninguno). */
uint32_t nucleo_send_toque(nucleo_t *n, uint32_t to, uint8_t channel, const uint8_t *payload, size_t len,
                           uint32_t reply_id, uint8_t want_ack);
uint32_t nucleo_send_nodeinfo(nucleo_t *n, uint32_t to, uint8_t want_response);
uint32_t nucleo_send_position(nucleo_t *n, uint8_t channel, int32_t lat_i, int32_t lon_i, int32_t alt, uint32_t time);
/* Posición propia (grados x 1e7, metros, segundos unix o 0). fixed = 1: posición fija (repetidor, refugio), manda
 * sobre la del host. fixed = 0: la del host (GPS del móvil); se ignora si hay una fija (devuelve -1).
 * El núcleo la reparte sola: al cambiar de origen, cada pos_interval_s y, con pos_smart, al moverse 100 m. Va por el
 * primer canal con pos_precision > 0 y con su precisión. */
int nucleo_set_position(nucleo_t *n, int32_t lat_i, int32_t lon_i, int32_t alt, uint32_t time, uint8_t fixed);
void nucleo_clear_fixed_position(nucleo_t *n);
void nucleo_set_position_interval(nucleo_t *n, uint32_t secs, uint8_t smart);
int nucleo_set_channel_precision(nucleo_t *n, uint8_t idx, uint8_t bits);
void nucleo_request_status(nucleo_t *n);
/* Envía un protobuf Data ya codificado (como lo manda la app de Meshtastic). id = 0: se elige uno.
 * want_ack: se reintenta como Meshtastic y se avisa con NUCLEO_EV_ACK. hop_limit = 0: el configurado.
 * Devuelve el id, o 0 con *err = NUCLEO_ERR_* si no se puede. */
uint32_t nucleo_send_data(nucleo_t *n, uint32_t to, uint8_t channel, const uint8_t *data, size_t len, uint32_t id,
                          uint8_t want_ack, uint8_t hop_limit, uint8_t *err);
int nucleo_tx_free(const nucleo_t *n);   /* huecos libres para envíos fiables */

const nucleo_node_t *nucleo_node(const nucleo_t *n, uint32_t num);
float nucleo_channel_util(const nucleo_t *n);   /* % del último minuto */

/* Utilidades (también para pruebas) */
uint32_t nucleo_djb2(const char *s);
const char *nucleo_preset_name(nucleo_preset_t p);
uint32_t nucleo_time_on_air_ms(uint8_t sf, uint32_t bw_hz, uint8_t cr, uint16_t preamble, size_t len);
/* Descifra/cifra (es la misma operación) una carga de canal en su sitio. */
void nucleo_channel_crypt(const nucleo_channel_t *c, uint32_t from, uint32_t id, uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif
#endif
