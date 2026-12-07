/* Mensajes de un toque: formato v1, ida y vuelta, tamaños y textos. GPL-3.0-or-later. */
#include "toque.h"
#include <stdio.h>
#include <string.h>

static int fallos;
#define CHECK(c) do { if (!(c)) { fallos++; printf("FALLO %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    uint8_t b[TOQUE_MAX];
    char txt[160];
    toque_t t, r;

    /* pieza abatida en el puesto 4, jabalí, 1: 5 bytes exactos */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_ABATIDA; t.puesto = 4; t.especie = ESP_JABALI; t.cantidad = 1;
    t.has = TQ_PUESTO | TQ_ESPECIE | TQ_CANTIDAD;
    size_t n = toque_codificar(&t, b);
    CHECK(n == 5 && memcmp(b, "\x11\x01\x04\x01\x01", 5) == 0);
    CHECK(toque_decodificar(b, n, &r) && r.codigo == TOQUE_ABATIDA && r.puesto == 4 && r.especie == ESP_JABALI &&
          r.cantidad == 1 && r.version == TOQUE_VERSION && toque_conocido(&r));
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Res abatida, jabalí (puesto 4)") == 0);

    /* datos omitidos al final: herida sólo con puesto */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_HERIDA; t.puesto = 12; t.has = TQ_PUESTO;
    n = toque_codificar(&t, b);
    CHECK(n == 3);
    CHECK(toque_decodificar(b, n, &r) && r.has == TQ_PUESTO && r.puesto == 12);
    /* falta el puesto pero hay especie: el puesto va a 0 y vuelve como "no se sabe" */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_HERIDA; t.especie = ESP_CIERVO; t.has = TQ_ESPECIE;
    n = toque_codificar(&t, b);
    CHECK(n == 4 && toque_decodificar(b, n, &r) && r.has == TQ_ESPECIE && r.especie == ESP_CIERVO);

    /* fin de batida: 2 bytes y con respaldo de texto */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_FIN;
    CHECK(toque_codificar(&t, b) == 2 && toque_con_texto(TOQUE_FIN) && !toque_con_texto(TOQUE_ABATIDA));

    /* emergencia con posición (negativa en longitud), ~1 m */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_EMERGENCIA; t.lat_e5 = 4041678; t.lon_e5 = -370379; t.has = TQ_POS;
    n = toque_codificar(&t, b);
    CHECK(n <= 2 + 4 + 3);
    CHECK(toque_decodificar(b, n, &r) && (r.has & TQ_POS) && r.lat_e5 == 4041678 && r.lon_e5 == -370379);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "EMERGENCIA: herido. Posición 40.41678,-3.70379") == 0);

    /* recibido */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_RECIBIDO; t.contesta = TOQUE_FIN; t.has = TQ_CONTESTA;
    n = toque_codificar(&t, b);
    CHECK(toque_decodificar(b, n, &r) && r.contesta == TOQUE_FIN);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Recibido: Fin: descargar y enfundar") == 0);

    /* catálogo más nuevo (código desconocido): se entiende que es un toque y se pide actualizar */
    uint8_t nuevo[] = {0x12, 40, 7};
    CHECK(toque_decodificar(nuevo, 3, &r) == 1 && !toque_conocido(&r) && r.version == 2);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Mensaje nº 40: actualiza la app") == 0);
    /* catálogo más nuevo con un dato de más al final: lo de la v1 se lee */
    uint8_t mas[] = {0x12, 1, 4, 1, 2, 99};
    CHECK(toque_decodificar(mas, sizeof(mas), &r) && toque_conocido(&r) && r.puesto == 4 && r.cantidad == 2);

    /* vocabulario de cazador (catálogo ampliado) */
    /* res abatida con sexo: el dato nuevo va al final, 6 bytes */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_ABATIDA; t.puesto = 3; t.especie = ESP_JABALI; t.cantidad = 2; t.sexo = 1;
    t.has = TQ_PUESTO | TQ_ESPECIE | TQ_CANTIDAD | TQ_SEXO;
    n = toque_codificar(&t, b);
    CHECK(n == 6 && toque_decodificar(b, n, &r) && r.sexo == 1 && (r.has & TQ_SEXO));
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Res abatida: 2 jabalí, macho (puesto 3)") == 0);
    /* menor: pieza; el grupo vale como especie */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_ABATIDA; t.especie = ESP_PERDIZ; t.has = TQ_ESPECIE;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Pieza abatida, perdiz") == 0);
    t.especie = ESP_MAYOR;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Res abatida, caza mayor") == 0);
    /* suelta con modalidad; en otras modalidades, "Empieza" */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_EMPIEZA; t.modalidad = 1; t.has = TQ_MODALIDAD;
    n = toque_codificar(&t, b);
    CHECK(n == 3 && toque_decodificar(b, n, &r) && r.modalidad == 1);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Suelta (montería o batida)") == 0);
    t.modalidad = 3;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Empieza (rececho)") == 0);
    t.has = 0;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Suelta") == 0);
    /* ahí te va, hacia un puesto */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_VA_HACIA; t.puesto = 7; t.especie = ESP_JABALI; t.has = TQ_PUESTO | TQ_ESPECIE;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Ahí te va, jabalí hacia el puesto 7") == 0);
    /* los demás nuevos */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_AGARRE; t.puesto = 5; t.has = TQ_PUESTO;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Agarre: hace falta rematar (puesto 5)") == 0);
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_RECOGIDA;
    CHECK(toque_codificar(&t, b) == 2);
    t.codigo = TOQUE_PERRO_HERIDO; t.perro = 12; t.has = TQ_PERRO;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Perro herido nº 12") == 0);
    CHECK(toque_especie(ESP_TORTOLA) && strcmp(toque_especie(ESP_CORVIDOS), "córvidos") == 0);
    /* senderismo y rescate (el número es el sector) */
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_PARADA;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Paramos a descansar") == 0);
    t.codigo = TOQUE_SIN_RESULTADO; t.puesto = 3; t.has = TQ_PUESTO;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "Sector revisado, sin resultados (sector 3)") == 0);
    memset(&t, 0, sizeof(t));
    t.codigo = TOQUE_LOCALIZADO; t.lat_e5 = 4115600; t.lon_e5 = 110700; t.has = TQ_POS;
    toque_decodificar(b, toque_codificar(&t, b), &r);
    toque_texto(&r, txt, sizeof(txt));
    CHECK(strcmp(txt, "PERSONA LOCALIZADA. Posición 41.15600,1.10700") == 0);
    CHECK(toque_con_texto(TOQUE_LOCALIZADO) && !toque_con_texto(TOQUE_INDICIO));
    /* un mensaje del catálogo anterior (sin sexo) se sigue leyendo igual */
    uint8_t viejo[] = {0x11, 1, 4, 1, 1};
    CHECK(toque_decodificar(viejo, 5, &r) && r.puesto == 4 && r.cantidad == 1 && !(r.has & TQ_SEXO));

    /* lo que no es un toque, o está cortado */
    uint8_t otro[] = {0x21, 1};
    CHECK(toque_decodificar(otro, 2, &r) == 0);
    uint8_t corto[] = {0x11, TOQUE_EMERGENCIA, 0x80};
    CHECK(toque_decodificar(corto, 3, &r) == 1 && !(r.has & TQ_POS));
    memset(&t, 0, sizeof(t));
    t.codigo = 0;
    CHECK(toque_codificar(&t, b) == 0);

    printf(fallos ? "MAL (%d fallos)\n" : "OK toque (%d fallos)\n", fallos);
    return fallos != 0;
}
