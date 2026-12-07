/* Protobuf mínimo. GPL-3.0-or-later. */
#include "pb.h"
#include <string.h>

static int rd_varint(pb_in_t *in, uint64_t *v)
{
    uint64_t r = 0;
    for (int s = 0; s < 64; s += 7) {
        if (in->p >= in->end)
            return 0;
        uint8_t b = *in->p++;
        r |= (uint64_t)(b & 0x7F) << s;
        if (!(b & 0x80)) {
            *v = r;
            return 1;
        }
    }
    return 0;
}

int pb_next(pb_in_t *in, pb_field_t *f)
{
    uint64_t key;
    if (in->err || in->p >= in->end)
        return 0;
    if (!rd_varint(in, &key))
        goto bad;
    f->field = (uint32_t)(key >> 3);
    f->wire = key & 7;
    f->data = 0;
    f->len = 0;
    f->v = 0;
    switch (f->wire) {
    case 0:
        if (!rd_varint(in, &f->v))
            goto bad;
        return 1;
    case 1:
        if (in->end - in->p < 8)
            goto bad;
        for (int i = 7; i >= 0; i--)
            f->v = (f->v << 8) | in->p[i];
        in->p += 8;
        return 1;
    case 5:
        if (in->end - in->p < 4)
            goto bad;
        f->v = (uint32_t)in->p[0] | ((uint32_t)in->p[1] << 8) | ((uint32_t)in->p[2] << 16) | ((uint32_t)in->p[3] << 24);
        in->p += 4;
        return 1;
    case 2: {
        uint64_t l;
        if (!rd_varint(in, &l) || l > (uint64_t)(in->end - in->p))
            goto bad;
        f->data = in->p;
        f->len = (size_t)l;
        in->p += l;
        return 1;
    }
    default:
        goto bad;
    }
bad:
    in->err = 1;
    return 0;
}

static void put(pb_out_t *o, uint8_t b)
{
    if (o->p < o->end)
        *o->p++ = b;
    else
        o->err = 1;
}
static void put_varint(pb_out_t *o, uint64_t v)
{
    do {
        uint8_t b = v & 0x7F;
        v >>= 7;
        put(o, v ? (uint8_t)(b | 0x80) : b);
    } while (v);
}
void pb_varint(pb_out_t *o, uint32_t field, uint64_t v)
{
    put_varint(o, (uint64_t)field << 3);
    put_varint(o, v);
}
void pb_fixed32(pb_out_t *o, uint32_t field, uint32_t v)
{
    put_varint(o, ((uint64_t)field << 3) | 5);
    for (int i = 0; i < 4; i++)
        put(o, (uint8_t)(v >> (8 * i)));
}
void pb_bytes(pb_out_t *o, uint32_t field, const void *data, size_t len)
{
    put_varint(o, ((uint64_t)field << 3) | 2);
    put_varint(o, len);
    if ((size_t)(o->end - o->p) < len) {
        o->err = 1;
        return;
    }
    memcpy(o->p, data, len);
    o->p += len;
}
void pb_string(pb_out_t *o, uint32_t field, const char *s) { pb_bytes(o, field, s, strlen(s)); }
