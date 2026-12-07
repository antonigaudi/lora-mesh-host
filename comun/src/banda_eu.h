/* Sub-bandas SRD de Europa (ERC/REC 70-03, anexo 1) que acepta el módem, con su límite.
 * Comprobado contra la tabla de regiones de Meshtastic 2.8.4 (EU_868: 869.4-869.65, 10 %, 27 dBm;
 * EU_433: 433-434, 10 %, 10 dBm). El resto de filas: de memoria, VERIFICAR con el CNAF antes del marcado CE.
 * El límite de potencia es PRA (ERP); el módem resta la ganancia de la antena (ANT_GAIN_DBI - 2.15). GPL-3.0-or-later. */
#ifndef BANDA_EU_H
#define BANDA_EU_H
#include <stdint.h>

typedef struct {
    uint32_t lo_hz, hi_hz;  /* el canal entero (centro ± BW/2) tiene que caber */
    uint16_t duty_permil;   /* 1000 = sin límite */
    int8_t erp_dbm;
} banda_t;

static const banda_t BANDAS_EU[] = {
    {433050000, 434790000, 100, 10},  /* 433 MHz: 10 %, 10 mW            */
    {863000000, 865000000, 1, 14},    /* 0,1 %, 25 mW                     */
    {865000000, 868000000, 10, 14},   /* 1 %, 25 mW                       */
    {868000000, 868600000, 10, 14},   /* 1 %, 25 mW                       */
    {868700000, 869200000, 1, 14},    /* 0,1 %, 25 mW                     */
    {869400000, 869650000, 100, 27},  /* 10 %, 500 mW  <- Meshtastic EU_868 */
    {869700000, 870000000, 1000, 7},  /* sin límite, 5 mW                 */
};
#define N_BANDAS_EU (sizeof(BANDAS_EU) / sizeof(BANDAS_EU[0]))

/* Devuelve la sub-banda donde cabe el canal entero, o 0. */
static inline const banda_t *banda_eu_buscar(uint32_t freq_hz, uint32_t bw_hz)
{
    uint32_t lo = freq_hz - bw_hz / 2, hi = freq_hz + bw_hz / 2;
    for (unsigned i = 0; i < N_BANDAS_EU; i++)
        if (lo >= BANDAS_EU[i].lo_hz && hi <= BANDAS_EU[i].hi_hz)
            return &BANDAS_EU[i];
    return 0;
}
#endif
