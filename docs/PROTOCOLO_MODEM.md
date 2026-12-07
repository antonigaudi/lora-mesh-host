# Protocolo módem ↔ host (versión 1)

Código: `comun/src/modem_proto.h` (lo comparten el firmware y el núcleo). GPL-3.0-or-later.

## Trama
```
COBS( tipo u8 | seq u8 | carga ... | crc16 u16 LE ) 0x00
```
- **COBS:** la trama no lleva ningún 0x00 dentro; el 0x00 marca el final. Si se pierde un byte, el lector se recupera
  en la trama siguiente.
- **CRC-16/CCITT-FALSE** (polinomio 0x1021, valor inicial 0xFFFF) de tipo + seq + carga. Si no cuadra, la trama se tira.
- Enteros en **little-endian**. El módem contesta con el mismo `seq` del host; lo que envía por su cuenta lleva seq 0.
- USB-serie a 115200 baudios, 8N1, sin control de flujo.

## Mensajes
| Tipo | Nombre | Sentido | Carga |
|---|---|---|---|
| 0x01 | HELLO | host → módem | u8 versión del host |
| 0x81 | INFO | módem → host | u8 versión, u8 placa (1 Heltec V2.0, 2 V2.1), u8 chip (1 SX1276, 2 SX1262), mac[6], i8 potencia máx. del chip, u16 versión fw, texto |
| 0x02 | CONFIG | host → módem | u32 frecuencia Hz, u32 BW Hz, u8 SF, u8 CR (5–8), u8 sync word, u16 preámbulo, i8 potencia pedida (dBm) |
| 0x82 | CONFIG_ACK | módem → host | u8 estado (0 ok, 1 fuera de banda, 2 parámetros), i8 potencia aplicada, u16 ranura ms, u16 duty ‰, u32 límite ms/hora |
| 0x03 | TX | host → módem | u16 id, u16 ranuras fijas, u16 ranuras aleatorias, paquete LoRa (1–255 bytes) |
| 0x04 | TX_CANCEL | host → módem | u16 id |
| 0x83 | TX_RESULT | módem → host | u16 id, u8 estado, u16 tiempo de aire ms |
| 0x85 | RX | módem → host | i16 RSSI dBm, i16 SNR × 4, i32 error de frecuencia Hz, u32 ms del módem, paquete |
| 0x06 | STATUS_REQ | host → módem | — |
| 0x86 | STATUS | módem → host | u32 s encendido, u32 aire usado última hora ms, u32 límite ms/hora, u32 RX ok, u32 RX CRC mal, u32 TX ok, u8 en cola, u16 batería mV |
| 0x07 | STANDBY | host → módem | — (radio en reposo; CONFIG vuelve a escuchar) |
| 0x8F | LOG | módem → host | u8 nivel, texto |

Estados de TX_RESULT: 0 enviado, 1 duty cycle, 2 demasiado largo, 3 sin configurar, 4 canal ocupado 30 s,
5 cancelado, 6 cola llena (8), 7 error de radio.

## Qué decide el módem (y no el host)
- **Sub-banda:** el canal entero (centro ± BW/2) tiene que caber en una sub-banda de `comun/src/banda_eu.h`; si no,
  CONFIG se rechaza.
- **Potencia:** se recorta al límite PRA de la sub-banda menos la ganancia de la antena (`ANT_GAIN_DBI`, al compilar)
  y al máximo del chip.
- **Duty cycle:** cuenta el tiempo de aire de la última hora (60 cubos de 1 minuto) y rechaza la transmisión que lo
  pasaría. El tiempo se apunta al empezar a transmitir.
- **Momento de transmitir:** espera `fijas × ranura + aleatorio(0, aleatorias) × ranura`; luego mira si hay alguien
  transmitiendo (estado del módem + CAD). Si el canal está ocupado, vuelve a esperar una ventana aleatoria; a los 30 s
  abandona. Ranura = 2,25 símbolos + 7,6 ms, como Meshtastic.
- **Sin host no hace nada:** la radio no escucha hasta recibir CONFIG. El servicio manda STANDBY al salir.
