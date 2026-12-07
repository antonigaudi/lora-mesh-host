/* Protocolo módem <-> host del nodo LoRa. Ver ../../docs/PROTOCOLO_MODEM.md. GPL-3.0-or-later.
 * Trama en el cable: COBS( tipo u8 | seq u8 | carga ... | crc16 LE ) seguida de un byte 0x00.
 * Enteros en little-endian. El módem contesta con el mismo seq del host; lo que envía por su cuenta lleva seq 0. */
#ifndef MODEM_PROTO_H
#define MODEM_PROTO_H
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MP_VERSION 1
#define MP_MAX_LORA 255                      /* carga LoRa máxima */
#define MP_MAX_PAYLOAD (MP_MAX_LORA + 32)    /* carga de trama máxima (RX lleva 12 bytes de metadatos) */
#define MP_MAX_RAW (2 + MP_MAX_PAYLOAD + 2)  /* tipo + seq + carga + crc */
#define MP_MAX_WIRE (MP_MAX_RAW + MP_MAX_RAW / 254 + 2)

/* host -> módem */
enum {
    MP_HELLO = 0x01,      /* u8 versión del host                                  -> MP_INFO          */
    MP_CONFIG = 0x02,     /* mp_config_t                                          -> MP_CONFIG_ACK    */
    MP_TX = 0x03,         /* u16 id, u16 base_slots, u16 rand_slots, paquete      -> MP_TX_RESULT     */
    MP_TX_CANCEL = 0x04,  /* u16 id                                               -> MP_TX_RESULT (cancelado) */
    MP_STATUS_REQ = 0x06, /* (vacío)                                              -> MP_STATUS        */
    MP_STANDBY = 0x07,    /* (vacío) radio en reposo, sin escuchar; CONFIG vuelve a escuchar          */
};
/* módem -> host */
enum {
    MP_INFO = 0x81,       /* u8 versión, u8 placa, u8 chip, mac[6], i8 pot_max_dbm, u16 version_fw, texto  */
    MP_CONFIG_ACK = 0x82, /* u8 estado, i8 potencia aplicada, u16 slot_ms, u16 duty_permil, u32 limite_ms_hora */
    MP_TX_RESULT = 0x83,  /* u16 id, u8 estado, u16 tiempo de aire ms                                       */
    MP_RX = 0x85,         /* i16 rssi dBm, i16 snr x4, i32 error frecuencia Hz, u32 ms, paquete              */
    MP_STATUS = 0x86,     /* mp_status_t                                                                    */
    MP_LOG = 0x8F,        /* u8 nivel, texto                                                                */
};

/* Estados */
enum { MP_OK = 0, MP_ERR_BAND = 1, MP_ERR_PARAM = 2 };                     /* CONFIG_ACK */
enum {                                                                      /* TX_RESULT */
    MP_TX_SENT = 0, MP_TX_DUTY = 1, MP_TX_TOO_LONG = 2, MP_TX_NOT_CONFIGURED = 3, MP_TX_BUSY = 4,
    MP_TX_CANCELLED = 5, MP_TX_QUEUE_FULL = 6, MP_TX_RADIO_ERROR = 7
};
enum { MP_BOARD_HELTEC_V2_0 = 1, MP_BOARD_HELTEC_V2_1 = 2 };                /* INFO.placa */
enum { MP_CHIP_SX1276 = 1, MP_CHIP_SX1262 = 2 };                            /* INFO.chip  */

typedef struct {
    uint32_t freq_hz;   /* centro del canal */
    uint32_t bw_hz;     /* 62500, 125000, 250000, 500000 ... */
    uint8_t sf;         /* 6..12 */
    uint8_t cr;         /* 5..8 (4/5 .. 4/8) */
    uint8_t sync_word;  /* Meshtastic: 0x2B */
    uint16_t preamble;  /* Meshtastic: 16 */
    int8_t power_dbm;   /* lo pedido; el módem lo recorta al límite legal */
} mp_config_t;
#define MP_CONFIG_LEN 14

typedef struct {
    uint32_t uptime_s;
    uint32_t tx_air_hour_ms;   /* tiempo de aire usado en la última hora */
    uint32_t tx_limit_hour_ms; /* límite por hora de la sub-banda configurada */
    uint32_t rx_ok, rx_crc_err, tx_ok;
    uint8_t queue;             /* transmisiones en espera */
    uint16_t batt_mv;          /* 0 si no se mide */
} mp_status_t;
#define MP_STATUS_LEN 27

/* Codificación de tramas */
size_t mp_cobs_encode(const uint8_t *in, size_t len, uint8_t *out);        /* devuelve bytes, sin el 0x00 final */
size_t mp_cobs_decode(const uint8_t *in, size_t len, uint8_t *out);        /* 0 si es inválida */
uint16_t mp_crc16(const uint8_t *p, size_t len);                           /* CRC-16/CCITT-FALSE */
/* Arma la trama completa (con el 0x00 final) en out[MP_MAX_WIRE]. Devuelve su longitud. */
size_t mp_frame_build(uint8_t type, uint8_t seq, const uint8_t *payload, size_t len, uint8_t *out);

/* Lector incremental: se le pasan bytes según llegan y avisa cuando hay una trama válida. */
typedef struct {
    uint8_t buf[MP_MAX_WIRE];
    size_t n;
    uint8_t raw[MP_MAX_RAW];
    uint32_t bad;        /* tramas descartadas (CRC, longitud) */
} mp_reader_t;
void mp_reader_init(mp_reader_t *r);
/* Devuelve 1 si con este byte se completa una trama válida: tipo, seq y carga apuntan dentro de r. */
int mp_reader_push(mp_reader_t *r, uint8_t byte, uint8_t *type, uint8_t *seq, const uint8_t **payload, size_t *len);

/* Ayudas little-endian */
static inline void mp_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void mp_put32(uint8_t *p, uint32_t v) { mp_put16(p, (uint16_t)v); mp_put16(p + 2, (uint16_t)(v >> 16)); }
static inline uint16_t mp_get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t mp_get32(const uint8_t *p) { return (uint32_t)mp_get16(p) | ((uint32_t)mp_get16(p + 2) << 16); }

void mp_config_pack(const mp_config_t *c, uint8_t out[MP_CONFIG_LEN]);
void mp_config_unpack(const uint8_t in[MP_CONFIG_LEN], mp_config_t *c);
void mp_status_pack(const mp_status_t *s, uint8_t out[MP_STATUS_LEN]);
void mp_status_unpack(const uint8_t in[MP_STATUS_LEN], mp_status_t *s);

#ifdef __cplusplus
}
#endif
#endif
