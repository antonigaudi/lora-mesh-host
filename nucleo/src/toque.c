/* Mensajes de un toque. Ver include/toque.h. GPL-3.0-or-later. */
#include "toque.h"
#include <stdio.h>
#include <string.h>

/* Datos de cada código, en orden */
#define CAMPOS 4
static const uint8_t campos[TOQUE_CODIGOS][CAMPOS] = {
    [TOQUE_ABATIDA] = {TQ_PUESTO, TQ_ESPECIE, TQ_CANTIDAD, TQ_SEXO},
    [TOQUE_HERIDA] = {TQ_PUESTO, TQ_ESPECIE, TQ_SEXO},
    [TOQUE_PERRO] = {TQ_PERRO},
    [TOQUE_EMPIEZA] = {TQ_MODALIDAD},
    [TOQUE_MUEVO] = {TQ_PUESTO},
    [TOQUE_EMERGENCIA] = {TQ_POS},
    [TOQUE_RECIBIDO] = {TQ_CONTESTA},
    [TOQUE_AGARRE] = {TQ_PUESTO, TQ_ESPECIE, TQ_SEXO},
    [TOQUE_VA_HACIA] = {TQ_PUESTO, TQ_ESPECIE, TQ_CANTIDAD},
    [TOQUE_FALLO] = {TQ_PUESTO, TQ_ESPECIE},
    [TOQUE_ATENTO] = {TQ_PUESTO},
    [TOQUE_PERRO_HERIDO] = {TQ_PERRO},
    [TOQUE_EN_POSICION] = {TQ_PUESTO},
    [TOQUE_SIN_RESULTADO] = {TQ_PUESTO},
    [TOQUE_INDICIO] = {TQ_PUESTO, TQ_POS},
    [TOQUE_LOCALIZADO] = {TQ_POS},
    [TOQUE_RELEVO] = {TQ_PUESTO},
    [TOQUE_VOLVEMOS] = {TQ_PUESTO},
};

static const char *const nombres[TOQUE_CODIGOS] = {
    [TOQUE_ABATIDA] = "Pieza abatida",
    [TOQUE_HERIDA] = "Herida, hay que pistear",
    [TOQUE_PERRO] = "Perro perdido",
    [TOQUE_EMPIEZA] = "Suelta",
    [TOQUE_FIN] = "Fin: descargar y enfundar",
    [TOQUE_MUEVO] = "Dejo el puesto",
    [TOQUE_AYUDA] = "Necesito ayuda (no urgente)",
    [TOQUE_EMERGENCIA] = "EMERGENCIA: herido",
    [TOQUE_RECIBIDO] = "Recibido",
    [TOQUE_AGARRE] = "Agarre: hace falta rematar",
    [TOQUE_VA_HACIA] = "Ahí te va",
    [TOQUE_FALLO] = "Fallo",
    [TOQUE_RECOGIDA] = "Recogida de puestos",
    [TOQUE_ATENTO] = "Atento",
    [TOQUE_PERRO_HERIDO] = "Perro herido",
    [TOQUE_SEGUIMOS] = "Seguimos",
    [TOQUE_PARADA] = "Paramos a descansar",
    [TOQUE_ESPERAD] = "Esperadme",
    [TOQUE_LLEGADO] = "He llegado",
    [TOQUE_VUELVO] = "Me doy la vuelta",
    [TOQUE_EN_POSICION] = "En posición",
    [TOQUE_SIN_RESULTADO] = "Sector revisado, sin resultados",
    [TOQUE_INDICIO] = "Indicio encontrado",
    [TOQUE_LOCALIZADO] = "PERSONA LOCALIZADA",
    [TOQUE_RELEVO] = "Necesitamos relevo",
    [TOQUE_VOLVEMOS] = "Volvemos a base",
};

static const char *const sexos[] = {"", "macho", "hembra", "cría"};
static const char *const modalidades[] = {
    "", "montería o batida", "aguardo", "rececho", "en mano o al salto", "ojeo", "puesto de paloma",
};
#define N_SEXOS (sizeof(sexos) / sizeof(sexos[0]))
#define N_MODALIDADES (sizeof(modalidades) / sizeof(modalidades[0]))

static const char *const especies[ESP_ESPECIES] = {
    "", "jabalí", "ciervo", "corzo", "gamo", "muflón", "rebeco", "cabra montés", "zorro", "liebre", "conejo",
    "perdiz", "codorniz", "torcaz", "zorzal", "pato", "otra especie",
    "caza mayor", "caza menor de pelo", "caza menor de pluma", "predador",
    "tórtola", "urraca", "córvidos",
};

const char *toque_nombre(uint8_t c) { return c && c < TOQUE_CODIGOS ? nombres[c] : 0; }
const char *toque_especie(uint32_t e) { return e && e < ESP_ESPECIES ? especies[e] : 0; }
int toque_con_texto(uint8_t c) { return c == TOQUE_FIN || c == TOQUE_EMERGENCIA || c == TOQUE_LOCALIZADO; }
/* En los de rescate el número es el del sector, no el de un puesto */
static int es_sector(uint8_t c) { return c >= TOQUE_EN_POSICION && c <= TOQUE_VOLVEMOS; }
int toque_es_mayor(uint32_t e) { return (e >= ESP_JABALI && e <= ESP_CABRA_MONTES) || e == ESP_MAYOR; }

static int put_v(uint8_t *o, size_t *n, uint32_t v)
{
    do {
        if (*n >= TOQUE_MAX)
            return 0;
        o[(*n)++] = (uint8_t)((v & 0x7F) | (v > 0x7F ? 0x80 : 0));
        v >>= 7;
    } while (v);
    return 1;
}

static int get_v(const uint8_t *in, size_t len, size_t *i, uint32_t *v)
{
    uint32_t r = 0;
    for (int s = 0; s < 35 && *i < len; s += 7) {
        uint8_t b = in[(*i)++];
        r |= (uint32_t)(b & 0x7F) << s;
        if (!(b & 0x80)) {
            *v = r;
            return 1;
        }
    }
    return 0;
}

static uint32_t zz(int32_t v) { return ((uint32_t)v << 1) ^ (uint32_t)(v >> 31); }
static int32_t unzz(uint32_t v) { return (int32_t)(v >> 1) ^ -(int32_t)(v & 1); }

size_t toque_codificar(const toque_t *t, uint8_t out[TOQUE_MAX])
{
    if (!t->codigo || t->codigo >= TOQUE_CODIGOS)
        return 0;
    size_t n = 0;
    out[n++] = (uint8_t)(TOQUE_TIPO << 4 | TOQUE_VERSION);
    out[n++] = t->codigo;
    /* hasta el último dato presente; los que falten antes van a 0 (= no se sabe) */
    int ultimo = -1;
    for (int k = 0; k < CAMPOS; k++)
        if (campos[t->codigo][k] && (t->has & campos[t->codigo][k]))
            ultimo = k;
    for (int k = 0; k <= ultimo; k++) {
        uint8_t c = campos[t->codigo][k];
        int ok = 1;
        int si = (t->has & c) != 0;
        switch (c) {
        case TQ_PUESTO: ok = put_v(out, &n, si ? t->puesto : 0); break;
        case TQ_ESPECIE: ok = put_v(out, &n, si ? t->especie : 0); break;
        case TQ_CANTIDAD: ok = put_v(out, &n, si ? t->cantidad : 0); break;
        case TQ_PERRO: ok = put_v(out, &n, si ? t->perro : 0); break;
        case TQ_CONTESTA: ok = put_v(out, &n, si ? t->contesta : 0); break;
        case TQ_SEXO: ok = put_v(out, &n, si ? t->sexo : 0); break;
        case TQ_MODALIDAD: ok = put_v(out, &n, si ? t->modalidad : 0); break;
        case TQ_POS: ok = put_v(out, &n, zz(t->lat_e5)) && put_v(out, &n, zz(t->lon_e5)); break;
        }
        if (!ok)
            return 0;
    }
    return n;
}

int toque_decodificar(const uint8_t *in, size_t len, toque_t *t)
{
    memset(t, 0, sizeof(*t));
    if (len < 2 || (in[0] >> 4) != TOQUE_TIPO)
        return 0;
    t->version = in[0] & 0x0F;
    t->codigo = in[1];
    if (!toque_conocido(t))
        return 1;
    size_t i = 2;
    for (int k = 0; k < CAMPOS && i < len; k++) {
        uint8_t c = campos[t->codigo][k];
        uint32_t v, w;
        if (!c || !get_v(in, len, &i, &v))
            break;
        switch (c) {
        case TQ_PUESTO: t->puesto = v; break;
        case TQ_ESPECIE: t->especie = v; break;
        case TQ_CANTIDAD: t->cantidad = v; break;
        case TQ_PERRO: t->perro = v; break;
        case TQ_CONTESTA: t->contesta = v; break;
        case TQ_SEXO: t->sexo = v; break;
        case TQ_MODALIDAD: t->modalidad = v; break;
        case TQ_POS:
            if (!get_v(in, len, &i, &w))
                return 0;
            t->lat_e5 = unzz(v);
            t->lon_e5 = unzz(w);
            break;
        }
        if (c == TQ_POS || v)   /* 0 = no se sabe */
            t->has |= c;
    }
    return 1;
}

/* Versiones futuras del catálogo sólo añaden códigos y datos al final: lo de la v1 se sigue entendiendo. */
int toque_conocido(const toque_t *t) { return t->version >= 1 && t->codigo && t->codigo < TOQUE_CODIGOS; }

static void grados(char *b, size_t cap, int32_t e5)
{
    uint32_t a = (uint32_t)(e5 < 0 ? -(int64_t)e5 : e5);
    snprintf(b, cap, "%s%u.%05u", e5 < 0 ? "-" : "", (unsigned)(a / 100000), (unsigned)(a % 100000));
}

size_t toque_texto(const toque_t *t, char *out, size_t cap)
{
    if (!cap)
        return 0;
    if (!toque_conocido(t)) {
        int k = snprintf(out, cap, "Mensaje nº %u: actualiza la app", t->codigo);
        return k > 0 ? (size_t)k < cap ? (size_t)k : cap - 1 : 0;
    }
    size_t n = 0;
#define ADD(...)                                                               \
    do {                                                                       \
        int k_ = snprintf(out + n, cap - n, __VA_ARGS__);                      \
        if (k_ > 0) n = n + (size_t)k_ < cap ? n + (size_t)k_ : cap - 1;       \
    } while (0)
    const char *nombre = nombres[t->codigo];
    if (t->codigo == TOQUE_ABATIDA && (t->has & TQ_ESPECIE) && toque_es_mayor(t->especie))
        nombre = "Res abatida";
    else if (t->codigo == TOQUE_EMPIEZA && (t->has & TQ_MODALIDAD) && t->modalidad != 1)
        nombre = "Empieza";
    ADD("%s", nombre);
    if ((t->has & TQ_CANTIDAD) && t->cantidad > 1)
        ADD(": %u", (unsigned)t->cantidad);
    if ((t->has & TQ_ESPECIE) && toque_especie(t->especie))
        ADD("%s%s", (t->has & TQ_CANTIDAD) && t->cantidad > 1 ? " " : ", ", toque_especie(t->especie));
    if ((t->has & TQ_SEXO) && t->sexo && t->sexo < N_SEXOS)
        ADD(", %s", sexos[t->sexo]);
    if ((t->has & TQ_MODALIDAD) && t->modalidad && t->modalidad < N_MODALIDADES)
        ADD(" (%s)", modalidades[t->modalidad]);
    if (t->has & TQ_PUESTO)
        ADD(t->codigo == TOQUE_VA_HACIA ? " hacia el puesto %u"
            : es_sector(t->codigo)      ? " (sector %u)"
                                        : " (puesto %u)",
            (unsigned)t->puesto);
    if (t->has & TQ_PERRO)
        ADD(" nº %u", (unsigned)t->perro);
    if ((t->has & TQ_CONTESTA) && toque_nombre((uint8_t)t->contesta))
        ADD(": %s", toque_nombre((uint8_t)t->contesta));
    if (t->has & TQ_POS) {
        char la[16], lo[16];
        grados(la, sizeof(la), t->lat_e5);
        grados(lo, sizeof(lo), t->lon_e5);
        ADD(". Posición %s,%s", la, lo);
    }
#undef ADD
    return n;
}
