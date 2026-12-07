/* Mensajes de un toque de la app de caza (puerto PRIVATE_APP = 256). GPL-3.0-or-later.
 *
 * Formato v1 (lo mínimo por el aire; el catálogo está en cada equipo y no se transmite):
 *   byte 0   tipo << 4 | versión del catálogo        (TOQUE_TIPO = 1, TOQUE_VERSION = 1 -> 0x11)
 *   byte 1   código (toque_codigo_t)
 *   2...     datos del código, varints en el orden de la tabla; los últimos se pueden omitir (= no se sabe)
 * Posición: latitud y longitud en grados * 1e5 (~1 m), zigzag + varint.
 * "Recibido" lleva el código al que contesta; el mensaje concreto va en Data.reply_id (campo estándar de Meshtastic).
 * Los avisos que tiene que leer todo el mundo (fin de batida, emergencia) se mandan además como texto normal para
 * quien lleve la app oficial (toque_texto).
 */
#ifndef TOQUE_H
#define TOQUE_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TOQUE_PORT 256
#define TOQUE_TIPO 1
#define TOQUE_VERSION 1
#define TOQUE_MAX 32   /* carga útil máxima */

typedef enum {
    TOQUE_ABATIDA = 1,     /* puesto, especie, cantidad, sexo: res abatida (mayor) / pieza abatida */
    TOQUE_HERIDA = 2,      /* puesto, especie, sexo: hay que pistear */
    TOQUE_PERRO = 3,       /* perro: perdido */
    TOQUE_EMPIEZA = 4,     /* modalidad: suelta (se sueltan los perros) / empieza */
    TOQUE_FIN = 5,         /* fin: descargar y enfundar (también como texto) */
    TOQUE_MUEVO = 6,       /* dejo el puesto: puesto */
    TOQUE_AYUDA = 7,       /* necesito ayuda, no urgente */
    TOQUE_EMERGENCIA = 8,  /* herido: posición (también como texto) */
    TOQUE_RECIBIDO = 9,    /* código al que contesta (+ Data.reply_id) */
    /* catálogo ampliado (vocabulario de cazador, 2026-12): sólo se añade al final */
    TOQUE_AGARRE = 10,     /* puesto, especie, sexo: los perros tienen agarrada una res, hace falta rematar */
    TOQUE_VA_HACIA = 11,   /* puesto (al que va), especie, cantidad: "ahí te va" */
    TOQUE_FALLO = 12,      /* puesto, especie: tiré y no cayó */
    TOQUE_RECOGIDA = 13,   /* recogida de puestos */
    TOQUE_ATENTO = 14,     /* puesto */
    TOQUE_PERRO_HERIDO = 15, /* perro */
    /* (2026-12): toques de los perfiles de senderismo y de búsqueda y rescate */
    TOQUE_SEGUIMOS = 16,   /* el grupo sigue la marcha */
    TOQUE_PARADA = 17,     /* paramos a descansar */
    TOQUE_ESPERAD = 18,    /* me quedo atrás: esperadme */
    TOQUE_LLEGADO = 19,    /* he llegado (al destino, a la cima) */
    TOQUE_VUELVO = 20,     /* me doy la vuelta */
    TOQUE_EN_POSICION = 21, /* sector (en el campo puesto): el equipo está en su sector */
    TOQUE_SIN_RESULTADO = 22, /* sector: revisado, sin resultados */
    TOQUE_INDICIO = 23,    /* sector, posición: indicio encontrado */
    TOQUE_LOCALIZADO = 24, /* posición: persona localizada (también como texto) */
    TOQUE_RELEVO = 25,     /* sector: necesitamos relevo */
    TOQUE_VOLVEMOS = 26,   /* sector: volvemos a base */
    TOQUE_CODIGOS = 27
} toque_codigo_t;

typedef enum {
    ESP_NINGUNA = 0, ESP_JABALI, ESP_CIERVO, ESP_CORZO, ESP_GAMO, ESP_MUFLON, ESP_REBECO, ESP_CABRA_MONTES, ESP_ZORRO,
    ESP_LIEBRE, ESP_CONEJO, ESP_PERDIZ, ESP_CODORNIZ, ESP_TORCAZ, ESP_ZORZAL, ESP_PATO, ESP_OTRA,
    /* 17-20: el grupo, cuando no se dice la especie */
    ESP_MAYOR, ESP_MENOR_PELO, ESP_MENOR_PLUMA, ESP_PREDADOR,
    /* 21-: especies añadidas después */
    ESP_TORTOLA, ESP_URRACA, ESP_CORVIDOS,
    ESP_ESPECIES
} toque_especie_t;

typedef struct {
    uint8_t version;          /* del catálogo de quien lo mandó */
    uint8_t codigo;
    uint8_t has;              /* bits de qué datos vienen (TQ_*) */
    uint32_t puesto, especie, cantidad, perro, contesta;
    uint32_t sexo;            /* 1 macho, 2 hembra, 3 cría */
    uint32_t modalidad;       /* 1 montería o batida, 2 aguardo, 3 rececho, 4 en mano o al salto, 5 ojeo, 6 paloma */
    int32_t lat_e5, lon_e5;   /* grados * 1e5 */
} toque_t;

enum { TQ_PUESTO = 1, TQ_ESPECIE = 2, TQ_CANTIDAD = 4, TQ_PERRO = 8, TQ_POS = 16, TQ_CONTESTA = 32, TQ_SEXO = 64,
       TQ_MODALIDAD = 128 };

/* Devuelve los bytes escritos (0 si no cabe o el código no existe). */
size_t toque_codificar(const toque_t *t, uint8_t out[TOQUE_MAX]);
/* 1 si es un mensaje de un toque bien formado. Un código o versión desconocidos también se devuelven (codigo y
 * version tal cual) para poder decir "actualiza la app"; toque_conocido() lo distingue. */
int toque_decodificar(const uint8_t *in, size_t len, toque_t *t);
int toque_conocido(const toque_t *t);
/* ¿Se manda además como texto? */
int toque_con_texto(uint8_t codigo);
/* Texto en español para mostrar (y para el respaldo de texto). Devuelve la longitud. */
size_t toque_texto(const toque_t *t, char *out, size_t cap);
const char *toque_nombre(uint8_t codigo);
const char *toque_especie(uint32_t especie);
/* 1 si la especie (o el grupo) es caza mayor: el mensaje dice "res" en vez de "pieza" */
int toque_es_mayor(uint32_t especie);

#ifdef __cplusplus
}
#endif
#endif
