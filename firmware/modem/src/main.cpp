// Firmware MÓDEM del nodo LoRa para Heltec WiFi LoRa 32 V2 (SX1276). GPL-3.0-or-later.
// La placa sólo hace de radio: el host (servicio en PC/Pi, móvil o el núcleo en otro chip) lleva toda la lógica.
// Lo único que decide la placa es lo que tiene que cumplirse siempre, conecte lo que conecte:
//   - que el canal esté dentro de una sub-banda permitida, potencia (PRA) y DUTY CYCLE de esa sub-banda;
//   - escuchar antes de transmitir y esperar la ventana de contienda que pide el host (tiempos de ms, cerca de la radio).
// Protocolo: ../../docs/PROTOCOLO_MODEM.md (comun/src/modem_proto.h).
#include <Arduino.h>
#include <RadioLib.h>
#include <esp_mac.h>
#include "modem_proto.h"
#include "banda_eu.h"

#define FW_VERSION 1
// Pines Heltec V2 (variants/esp32/heltec_v2* de Meshtastic 2.8.4)
#define PIN_NSS 18
#define PIN_RST 14
#define PIN_DIO0 26
#define PIN_DIO1 35
#define PIN_LED 25
#define PIN_VEXT 21      // activo a nivel bajo
#define PIN_OLED_RST 16  // la pantalla se deja en reset (apagada): el módem no la usa
#define SX1276_MAX_DBM 20

static SX1276 radio = new Module(PIN_NSS, PIN_DIO0, PIN_RST, PIN_DIO1);

// ------------------------------------------------------------------ estado
static bool configured = false;
static mp_config_t cfg;
static const banda_t *banda = nullptr;
static int8_t power_applied = 0;
static uint32_t slot_ms = 0;
static mp_status_t st;

enum RadioState { R_IDLE, R_RX, R_TX };
static RadioState rstate = R_IDLE;
static volatile bool irq_flag = false;
static uint32_t tx_started_ms = 0, tx_toa_ms = 0;

#if defined(ESP32)
ICACHE_RAM_ATTR
#endif
static void on_dio0() { irq_flag = true; }

// ------------------------------------------------------------------ duty cycle: 60 cubos de 1 minuto
static uint32_t air_bucket[60];
static uint32_t air_bucket_min[60];  // minuto absoluto al que pertenece cada cubo

// millis() da la vuelta a los 49,7 días: se cuentan las vueltas para que los minutos sigan creciendo
// y el cómputo de la última hora no se pierda en ese momento
static uint32_t now_min()
{
    static uint32_t last_ms, wraps;
    uint32_t t = millis();
    if (t < last_ms)
        wraps++;
    last_ms = t;
    return (uint32_t)((((uint64_t)wraps << 32) | t) / 60000ULL);
}
static uint32_t air_last_hour()
{
    uint32_t m = now_min(), sum = 0;
    for (int i = 0; i < 60; i++)
        if (m - air_bucket_min[i] < 60)
            sum += air_bucket[i];
    return sum;
}
static void air_add(uint32_t ms)
{
    uint32_t m = now_min();
    int i = m % 60;
    if (air_bucket_min[i] != m) {
        air_bucket_min[i] = m;
        air_bucket[i] = 0;
    }
    air_bucket[i] += ms;
}
static uint32_t air_limit_hour() { return banda ? (uint32_t)banda->duty_permil * 3600UL : 0; }  // ms por hora

// ------------------------------------------------------------------ cola de transmisión
struct TxItem {
    bool used;
    uint16_t id, rand_slots;
    uint8_t len;
    uint8_t seq;
    uint32_t due_ms;      // cuándo toca intentar transmitir
    uint32_t first_ms;    // para abandonar si el canal sigue ocupado
    uint8_t data[MP_MAX_LORA];
};
#define TXQ 8
static TxItem txq[TXQ];
#define BUSY_GIVEUP_MS 30000UL

// ------------------------------------------------------------------ envío de tramas al host
static void send_frame(uint8_t type, uint8_t seq, const uint8_t *p, size_t n)
{
    static uint8_t wire[MP_MAX_WIRE];
    size_t w = mp_frame_build(type, seq, p, n, wire);
    Serial.write(wire, w);
}
static void send_log(uint8_t level, const char *txt)
{
    uint8_t b[96];
    size_t n = strnlen(txt, sizeof(b) - 1);
    b[0] = level;
    memcpy(b + 1, txt, n);
    send_frame(MP_LOG, 0, b, n + 1);
}
static void send_tx_result(uint8_t seq, uint16_t id, uint8_t status, uint16_t toa)
{
    uint8_t b[5];
    mp_put16(b, id);
    b[2] = status;
    mp_put16(b + 3, toa);
    send_frame(MP_TX_RESULT, seq, b, sizeof(b));
}

static uint16_t batt_mv()
{
#ifdef BATT_PIN
    return (uint16_t)(analogReadMilliVolts(BATT_PIN) * 3.2f);  // divisor 220k + 100k
#else
    return 0;
#endif
}

// ------------------------------------------------------------------ radio
static void start_rx()
{
    if (!configured)
        return;
    irq_flag = false;
    int s = radio.startReceive();
    rstate = (s == RADIOLIB_ERR_NONE) ? R_RX : R_IDLE;
    if (s != RADIOLIB_ERR_NONE)
        send_log(2, "startReceive fallo");
}

static uint32_t toa_ms(size_t len) { return (uint32_t)((radio.getTimeOnAir(len) + 999) / 1000); }

static void handle_config(uint8_t seq, const uint8_t *p, size_t n)
{
    uint8_t ack[10] = {0};
    mp_config_t c;
    if (n != MP_CONFIG_LEN) {
        ack[0] = MP_ERR_PARAM;
        send_frame(MP_CONFIG_ACK, seq, ack, sizeof(ack));
        return;
    }
    mp_config_unpack(p, &c);
    const banda_t *b = banda_eu_buscar(c.freq_hz, c.bw_hz);
    if (!b) {
        ack[0] = MP_ERR_BAND;
        send_frame(MP_CONFIG_ACK, seq, ack, sizeof(ack));
        return;
    }
    // límite legal PRA -> potencia conducida: PRA = P + G(dBi) - 2.15
    int lim = (int)floorf(b->erp_dbm - (ANT_GAIN_DBI - 2.15f));
    int pw = c.power_dbm;
    if (pw > lim) pw = lim;
    if (pw > SX1276_MAX_DBM) pw = SX1276_MAX_DBM;
    if (pw < 2) pw = 2;  // mínimo del PA_BOOST de la Heltec
    int s = radio.begin(c.freq_hz / 1e6f, c.bw_hz / 1e3f, c.sf, c.cr, c.sync_word, pw, c.preamble, 0);
    if (s == RADIOLIB_ERR_NONE) s = radio.setCRC(true);
    if (s != RADIOLIB_ERR_NONE) {
        configured = false;
        rstate = R_IDLE;
        ack[0] = MP_ERR_PARAM;
        send_frame(MP_CONFIG_ACK, seq, ack, sizeof(ack));
        return;
    }
    radio.setDio0Action(on_dio0, RISING);
    cfg = c;
    banda = b;
    power_applied = pw;
    configured = true;
    // ranura = CAD (2,25 símbolos en SX127x) + propagación/cambio/MAC (7,6 ms), como Meshtastic
    float sym_ms = (float)(1UL << c.sf) / (c.bw_hz / 1000.0f);
    slot_ms = (uint32_t)(2.25f * sym_ms + 7.6f);
    ack[0] = MP_OK;
    ack[1] = (uint8_t)(int8_t)pw;
    mp_put16(ack + 2, (uint16_t)slot_ms);
    mp_put16(ack + 4, b->duty_permil);
    mp_put32(ack + 6, air_limit_hour());
    send_frame(MP_CONFIG_ACK, seq, ack, sizeof(ack));
    start_rx();
}

static uint32_t rand_delay(uint16_t rand_slots) { return rand_slots ? (esp_random() % rand_slots) * slot_ms : 0; }

static void handle_tx(uint8_t seq, const uint8_t *p, size_t n)
{
    if (n < 6) return;
    uint16_t id = mp_get16(p), base = mp_get16(p + 2), rnd = mp_get16(p + 4);
    size_t len = n - 6;
    if (!configured) { send_tx_result(seq, id, MP_TX_NOT_CONFIGURED, 0); return; }
    if (len == 0 || len > MP_MAX_LORA) { send_tx_result(seq, id, MP_TX_TOO_LONG, 0); return; }
    // el duty cycle se comprueba ya, y otra vez justo antes de transmitir
    if (air_last_hour() + toa_ms(len) > air_limit_hour()) { send_tx_result(seq, id, MP_TX_DUTY, 0); return; }
    for (int i = 0; i < TXQ; i++) {
        if (!txq[i].used) {
            TxItem &t = txq[i];
            t.used = true;
            t.id = id;
            t.seq = seq;
            t.rand_slots = rnd;
            t.len = (uint8_t)len;
            memcpy(t.data, p + 6, len);
            t.first_ms = millis();
            t.due_ms = t.first_ms + base * slot_ms + rand_delay(rnd);
            return;
        }
    }
    send_tx_result(seq, id, MP_TX_QUEUE_FULL, 0);
}

static void handle_cancel(uint8_t seq, const uint8_t *p, size_t n)
{
    if (n < 2) return;
    uint16_t id = mp_get16(p);
    for (int i = 0; i < TXQ; i++)
        if (txq[i].used && txq[i].id == id) {
            txq[i].used = false;
            send_tx_result(txq[i].seq, id, MP_TX_CANCELLED, 0);
        }
}

// ¿Hay alguien transmitiendo? Estado del módem (preámbulo / cabecera / recibiendo) + CAD.
static bool channel_busy()  // ojo: scanChannel deja la radio en reposo y puede activar irq_flag
{
    int16_t ms = radio.getModemStatus();  // RegModemStat: bit0 señal, bit1 sincronizado, bit2 RX en curso, bit3 cabecera
    if (ms >= 0 && (ms & 0x0B))
        return true;
    int16_t cad = radio.scanChannel();
    return cad != RADIOLIB_CHANNEL_FREE;
}

static void try_transmit()
{
    if (rstate == R_TX || !configured) return;
    uint32_t now = millis();
    int pick = -1;
    for (int i = 0; i < TXQ; i++)
        if (txq[i].used && (int32_t)(now - txq[i].due_ms) >= 0 && (pick < 0 || (int32_t)(txq[i].due_ms - txq[pick].due_ms) < 0))
            pick = i;
    if (pick < 0) return;
    TxItem &t = txq[pick];
    uint32_t toa = toa_ms(t.len);
    if (air_last_hour() + toa > air_limit_hour()) {
        t.used = false;
        send_tx_result(t.seq, t.id, MP_TX_DUTY, 0);
        return;
    }
    if (channel_busy()) {
        if (now - t.first_ms > BUSY_GIVEUP_MS) {
            t.used = false;
            send_tx_result(t.seq, t.id, MP_TX_BUSY, 0);
        } else {
            t.due_ms = now + slot_ms + rand_delay(t.rand_slots ? t.rand_slots : 8);
        }
        start_rx();  // scanChannel deja la radio en reposo
        return;
    }
    irq_flag = false;
    int s = radio.startTransmit(t.data, t.len);
    if (s != RADIOLIB_ERR_NONE) {
        t.used = false;
        send_tx_result(t.seq, t.id, MP_TX_RADIO_ERROR, 0);
        start_rx();
        return;
    }
    digitalWrite(PIN_LED, HIGH);
    rstate = R_TX;
    tx_started_ms = now;
    tx_toa_ms = toa;
    air_add(toa);  // se apunta al empezar: así nunca se cuenta de menos
    t.due_ms = 0xFFFFFFFF;  // marca "en el aire": queda ocupado hasta el fin de TX
}

static void on_radio_irq()
{
    if (rstate == R_TX) {
        radio.finishTransmit();
        digitalWrite(PIN_LED, LOW);
        for (int i = 0; i < TXQ; i++)
            if (txq[i].used && txq[i].due_ms == 0xFFFFFFFF) {
                txq[i].used = false;
                st.tx_ok++;
                send_tx_result(txq[i].seq, txq[i].id, MP_TX_SENT, (uint16_t)tx_toa_ms);
            }
        start_rx();
        return;
    }
    if (rstate == R_RX) {
        uint8_t b[12 + MP_MAX_LORA];
        size_t len = radio.getPacketLength();
        if (len > MP_MAX_LORA) len = MP_MAX_LORA;
        int s = radio.readData(b + 12, len);
        if (s == RADIOLIB_ERR_NONE) {
            st.rx_ok++;
            mp_put16(b, (uint16_t)(int16_t)lroundf(radio.getRSSI()));
            mp_put16(b + 2, (uint16_t)(int16_t)lroundf(radio.getSNR() * 4));
            mp_put32(b + 4, (uint32_t)(int32_t)lroundf(radio.getFrequencyError()));
            mp_put32(b + 8, millis());
            send_frame(MP_RX, 0, b, 12 + len);
        } else if (s == RADIOLIB_ERR_CRC_MISMATCH) {
            st.rx_crc_err++;
        }
        start_rx();
    }
}

// ------------------------------------------------------------------ host
static mp_reader_t rd;

static void handle_frame(uint8_t type, uint8_t seq, const uint8_t *p, size_t n)
{
    switch (type) {
    case MP_HELLO: {
        uint8_t b[16 + 32];
        b[0] = MP_VERSION;
        b[1] = BOARD_ID;
        b[2] = MP_CHIP_SX1276;
        esp_read_mac(b + 3, ESP_MAC_WIFI_STA);
        b[9] = SX1276_MAX_DBM;
        mp_put16(b + 10, FW_VERSION);
        const char *txt = BOARD_ID == MP_BOARD_HELTEC_V2_1 ? "heltec-v2.1 modem" : "heltec-v2.0 modem";
        size_t tl = strlen(txt);
        memcpy(b + 12, txt, tl);
        send_frame(MP_INFO, seq, b, 12 + tl);
        break;
    }
    case MP_CONFIG: handle_config(seq, p, n); break;
    case MP_TX: handle_tx(seq, p, n); break;
    case MP_TX_CANCEL: handle_cancel(seq, p, n); break;
    case MP_STATUS_REQ: {
        uint8_t b[MP_STATUS_LEN];
        st.uptime_s = millis() / 1000;
        st.tx_air_hour_ms = air_last_hour();
        st.tx_limit_hour_ms = air_limit_hour();
        st.queue = 0;
        for (int i = 0; i < TXQ; i++) st.queue += txq[i].used;
        st.batt_mv = batt_mv();
        mp_status_pack(&st, b);
        send_frame(MP_STATUS, seq, b, sizeof(b));
        break;
    }
    case MP_STANDBY:
        for (int i = 0; i < TXQ; i++)
            if (txq[i].used) { txq[i].used = false; send_tx_result(txq[i].seq, txq[i].id, MP_TX_CANCELLED, 0); }
        radio.standby();
        configured = false;
        rstate = R_IDLE;
        break;
    default: send_log(1, "tipo desconocido"); break;
    }
}

void setup()
{
    Serial.setRxBufferSize(2048);
    Serial.begin(115200);
    pinMode(PIN_LED, OUTPUT);
    digitalWrite(PIN_LED, LOW);
    pinMode(PIN_VEXT, OUTPUT);
    digitalWrite(PIN_VEXT, LOW);       // Vext encendido (alimenta también el amplificador de la antena)
    pinMode(PIN_OLED_RST, OUTPUT);
    digitalWrite(PIN_OLED_RST, LOW);   // pantalla apagada
    mp_reader_init(&rd);
    // Sin host la placa no hace nada: la radio no se configura hasta recibir CONFIG.
}

void loop()
{
    while (Serial.available()) {
        uint8_t type, seq;
        const uint8_t *p;
        size_t n;
        if (mp_reader_push(&rd, (uint8_t)Serial.read(), &type, &seq, &p, &n))
            handle_frame(type, seq, p, n);
    }
    if (irq_flag) {
        irq_flag = false;
        on_radio_irq();
    }
    // red de seguridad: si la interrupción de fin de TX no llega en 3 x tiempo de aire, error de radio
    if (rstate == R_TX && millis() - tx_started_ms > 3 * tx_toa_ms + 500) {
        send_log(2, "TX sin fin: reinicio radio");
        radio.standby();
        digitalWrite(PIN_LED, LOW);
        for (int i = 0; i < TXQ; i++)
            if (txq[i].used && txq[i].due_ms == 0xFFFFFFFF) {
                txq[i].used = false;
                send_tx_result(txq[i].seq, txq[i].id, MP_TX_RADIO_ERROR, 0);
            }
        start_rx();
    }
    try_transmit();
}
