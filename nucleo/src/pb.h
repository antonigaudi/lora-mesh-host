/* Protobuf mínimo (sólo lo que usa el núcleo): lectura por campos y escritura. GPL-3.0-or-later. */
#ifndef NUCLEO_PB_H
#define NUCLEO_PB_H
#include <stdint.h>
#include <stddef.h>

typedef struct {
    const uint8_t *p, *end;
    int err;
} pb_in_t;
typedef struct {
    uint32_t field;
    uint8_t wire;      /* 0 varint, 1 64 bits, 2 longitud, 5 32 bits */
    uint64_t v;        /* varint / fijo */
    const uint8_t *data; /* longitud */
    size_t len;
} pb_field_t;
/* Devuelve 1 con el siguiente campo, 0 al acabar o si hay error (in->err). */
int pb_next(pb_in_t *in, pb_field_t *f);

typedef struct {
    uint8_t *p, *end;
    int err;
} pb_out_t;
void pb_varint(pb_out_t *o, uint32_t field, uint64_t v);
void pb_fixed32(pb_out_t *o, uint32_t field, uint32_t v);
void pb_bytes(pb_out_t *o, uint32_t field, const void *data, size_t len);
void pb_string(pb_out_t *o, uint32_t field, const char *s);
#endif
