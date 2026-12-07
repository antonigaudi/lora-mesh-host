# Arquitectura: nodo LoRa = módem + host

La placa es un módem que no sabe de redes y cada protocolo es un núcleo en el host. Este documento describe la
arquitectura con el primer núcleo, el de **Meshtastic**; el de **MeshCore** sigue el mismo esquema sin tocar el módem
([MESHCORE.md](MESHCORE.md)) y **Reticulum** está planificado (ver la hoja de ruta del [README](../README.md)).

Versión de referencia: **Meshtastic 2.8.4**. Los detalles usados en el núcleo están comprobados contra ese código; lo
que sigue marcado **(verificar)** no se ha comprobado todavía.

## 0. Decisiones de partida
- La placa (Heltec V2 / V3) **sólo envía y recibe** por radio, igual que el [RNode](https://unsigned.io/rnode/) de Reticulum, que es la arquitectura de referencia de
  este proyecto (sin usar su código).
- **Toda la lógica va en el host.**
- Tiene que ser **compatible por aire con las redes que ya existen** (Meshtastic primero; después MeshCore y Reticulum)
  **con el mismo firmware de módem**.
- Hosts: **móvil (Bluetooth), Raspberry Pi / Linux y ordenador (USB)**, y también **aparatos dedicados con pocos
  recursos** (por ejemplo, con botones para enviar avisos básicos).
- Sin host, la placa no hace nada.
- En Linux, el núcleo se sirve a las apps con un **servicio** (`nodod`): es el único que abre el módem y atiende a
  varias apps a la vez. Ver [SERVICIO.md](SERVICIO.md).

## 1. Capas

```
 ┌──────────────────────────── HOST ────────────────────────────┐
 │  Interfaz: app móvil · programa en PC · servicio en Pi ·     │
 │            botones y LED de un aparato dedicado              │
 ├──────────────────────────────────────────────────────────────┤
 │  NÚCLEO (librería portable en C): protocolo Meshtastic       │
 │  cifrado · canales · retransmisión · rutas · nodos ·         │
 │  mensajes · posición · telemetría · ACK                      │
 ├──────────────────────────────────────────────────────────────┤
 │  Transporte: USB-serie · UART · Bluetooth LE                 │
 └──────────────────────────────┬───────────────────────────────┘
                                │  protocolo módem (sección 3)
 ┌──────────────────────── MÓDEM (placa) ────────────────────────┐
 │  Radio LoRa (SX1276 en V2, SX1262 en V3) · escuchar antes de  │
 │  transmitir · ventana de contienda · DUTY CYCLE y POTENCIA    │
 └───────────────────────────────────────────────────────────────┘
```

### Por qué el núcleo es una librería en C
El mismo código tiene que correr en el móvil (Android/iOS a través de una capa nativa), en la Pi y el PC (con una capa
para Python), **y en microcontroladores** (ESP32, RP2040) para los aparatos dedicados. Por eso: C portable, sin depender
del sistema operativo y con memoria reservada de antemano.

Un aparato dedicado puede llevar el núcleo en **el mismo ESP32 que hace de módem**, en otra tarea, pero hablando con el
módem por la misma interfaz que un host externo. Así la separación se mantiene y el código es el mismo.

### Equipos todo en uno (módem + núcleo + interfaz en el mismo aparato)
Equipos como el **LilyGO T-Deck** (ESP32-S3 + SX1262 + pantalla + teclado + trackball, con PSRAM de sobra) pueden
ejecutar a la vez el firmware del módem y el núcleo con su interfaz. Funcionan solos, sin móvil ni PC. **(verificar** las
especificaciones de cada modelo antes de elegirlo):

| Tipo | Ejemplos | Chip | Interfaz |
|---|---|---|---|
| Con teclado y pantalla | LilyGO T-Deck | ESP32-S3 | Mensajería completa |
| Con GPS | LilyGO T-Beam, Heltec Wireless Tracker | ESP32 / ESP32-S3 | Posición + botones |
| Bajo consumo | LilyGO T-Echo, RAK WisBlock | nRF52840 | Pantalla de tinta electrónica, botones |
| Placa sencilla + botones | Heltec V3 / V2 en carcasa con botonera | ESP32-S3 / ESP32 | Botones y LED: "OK", "Ayuda", posición |

Cómo se organiza dentro del chip:
```
 ┌──────────────── un solo chip (ej. ESP32-S3 del T-Deck) ────────────────┐
 │  tarea INTERFAZ (pantalla, teclado, botones)                           │
 │  tarea NÚCLEO (protocolo Meshtastic)                                   │
 │        │  cola en memoria con los MISMOS mensajes del protocolo módem  │
 │  tarea MÓDEM (radio, CAD, contienda, duty cycle)                       │
 └────────────────────────────────────────────────────────────────────────┘
```
- El módem y el núcleo se pasan los mismos mensajes que por USB o Bluetooth (sección 3), pero por una cola en memoria,
  sin tramas. El código del núcleo es el mismo en el T-Deck, en la Pi y en el móvil.
- El mismo T-Deck puede funcionar como **solo módem** para un host externo: así sirve para pruebas y como puesto
  de mando.
- Los nRF52840 (T-Echo, RAK) obligan a que tanto el módem como el núcleo funcionen **también fuera del ESP32**: otra razón
  para escribir el núcleo en C portable y la parte de radio sobre una librería común (por ejemplo RadioLib, que cubre
  SX1262 y SX1276 en ESP32 y nRF52 **(verificar)**).
- Aquí la ventana de contienda no sufre la latencia de Bluetooth, pero se deja igualmente en el módem para que el
  código sea el mismo en todos los equipos.

## 2. Qué hace cada parte

### Módem (firmware de la placa)
- Configurar la radio: frecuencia, ancho de banda, SF, CR, palabra de sincronización y preámbulo (en Meshtastic: 0x2B
  y 16 símbolos **(verificar)**).
- Transmitir el paquete que le da el host, tal cual, y **devolver los que recibe con RSSI, SNR y hora**.
- **Escuchar antes de transmitir** (CAD) y **ventana de contienda**: el host le pasa el paquete y los parámetros de la
  ventana, y el módem elige el momento. Esto tiene que ir en el módem porque la latencia de Bluetooth (decenas de ms)
  descuadraría los tiempos de retransmisión de Meshtastic, que dependen del SNR y de ranuras cortas.
- **Duty cycle y potencia máxima** según la región (EU_868: 10 % por hora, ventana deslizante). Si el host pide algo
  que se pasa, el módem lo rechaza. **No se fía del host**: así el equipo cumple la norma conecte lo que conecte, y es
  la parte que hay que certificar para el marcado CE.
- Nada más: no guarda nodos, no descifra, no retransmite por su cuenta.

### Núcleo (host)
Implementa el protocolo Meshtastic por aire **(verificar todo contra el firmware oficial)**:
- Cabecera de 16 bytes: destino, origen, id de paquete, banderas (hop limit, hop start, want_ack, via MQTT),
  hash del canal, siguiente salto, nodo que retransmite.
- Carga: protobuf `Data` cifrado con AES-CTR con la clave del canal (nonce = id de paquete + nodo origen).
  Canal por defecto LongFast con la clave por defecto.
- Mensajes directos con clave pública (Curve25519 + AES-CCM, desde la 2.5).
- Retransmisión por inundación con ventana de contienda según SNR, descarte de duplicados, límite de saltos.
  Siguiente salto para mensajes directos (desde la 2.6).
- Tipos de mensaje: texto, NodeInfo, posición, telemetría, enrutado y ACK.
- Lista de nodos, canales, perfiles ("batida", "apagón"), presupuesto de tiempo de aire (ver nota de duty cycle).

### Interfaz (host)
- **Móvil:** app propia por Bluetooth (ver riesgos: es el trabajo más grande).
- **Pi / Linux:** servicio que hace de repetidor o pasarela, con una API local para otros programas.
- **PC:** programa de puesto de mando y de pruebas, por USB.
- **Aparato dedicado:** botones y LED con acciones predefinidas: "OK", "Necesito ayuda", "Pieza abatida",
  enviar posición. Sin pantalla o con una pequeña.

## 3. Protocolo módem ↔ host (propuesta)
- Tramas con COBS + CRC16 por USB-CDC / UART. Por Bluetooth LE: un servicio GATT con una característica de escritura
  (host → módem) y otra de notificación (módem → host).
- Mensajes:

| Dirección | Mensaje | Contenido |
|---|---|---|
| host → módem | `HELLO` | Versión del protocolo |
| módem → host | `INFO` | Placa, chip de radio, versión, región, límites (potencia, duty cycle) |
| host → módem | `CONFIG` | Frecuencia, BW, SF, CR, sincronización, preámbulo, potencia |
| host → módem | `TX` | id local, paquete (≤ 255 bytes), parámetros de la ventana de contienda |
| módem → host | `TX_DONE` / `TX_REFUSED` | Resultado; motivo del rechazo (duty cycle, potencia, canal ocupado) |
| módem → host | `RX` | Paquete + RSSI + SNR + error de frecuencia + hora |
| módem → host | `STATUS` | Tiempo de aire usado en la última hora, ocupación del canal, batería |
| host → módem | `SLEEP` / `WAKE` | Ahorro de energía |

El detalle definitivo (versión 1) está en [PROTOCOLO_MODEM.md](PROTOCOLO_MODEM.md).

## 4. Servicio y API (Linux)
```
  app propia ──┐  JSON por socket Unix          ┌── módem por USB-serie (/dev/ttyUSB0)
  app propia ──┼──────────────────────┐         │   o por TCP (tcp://host:puerto, aire virtual)
  CLI / web  ──┘                      ▼         │
                                  ┌────────┐    │
  app oficial de Meshtastic ────► │ nodod  │ ───┘
  (TCP 4403, protobufs)           │ núcleo │
                                  └────────┘
                                   almacén (-D), clave PKI (-K), config (-S)
```
- **Dos puertas sobre el mismo nodo:** JSON por socket Unix (una línea por mensaje) para nuestras apps, y la **API de
  cliente de Meshtastic** por TCP para las apps oficiales, que lo ven como un nodo Meshtastic normal.
- Hasta 16 apps a la vez; cada una recibe sus respuestas y todas los eventos. Una app lenta se desconecta para no
  frenar a las demás.
- La API de Meshtastic (`nucleo/src/api_mt.c`) no depende del transporte: la misma servirá por Bluetooth cuando el
  núcleo corra dentro del ESP32.
- Referencia completa: [SERVICIO.md](SERVICIO.md). Mensajes de un toque: [TOQUES.md](TOQUES.md).

## 5. Licencias
- El núcleo se escribe a partir del protocolo y del código de Meshtastic: **GPL-3.0-or-later**, con el código publicado.
- "Meshtastic" es marca registrada: el nombre sólo se usa para indicar compatibilidad ("compatible con Meshtastic").
- AES: tiny-AES-c (dominio público, `nucleo/third_party/`).

## 6. Fases
1. ✅ **Firmware módem en Heltec V2** + protocolo por USB (`firmware/modem`, `PROTOCOLO_MODEM.md`).
   ✅ **Núcleo** (`nucleo/`): recibir/descifrar, texto, NodeInfo, posición, retransmisión.
   ✅ **Servicio `nodod`** (`servicio/`, `SERVICIO.md`): el único que abre el módem; varias apps a la vez por socket.
   ✅ **Placa real** (Heltec V2.1): arranca, configura y transmite.
   ✅ **Aire virtual** (`simulador/`): redes de `nodod` sin radio; el servicio acepta el módem por TCP.
   ✅ **ACK y reintentos** como Meshtastic.
   ✅ **Apps oficiales de Meshtastic** por TCP (`api_mt.c`): librería de Python y app de Android 2.8.5.
   ✅ **Compatibilidad por aire** con un nodo oficial (XIAO ESP32-S3, Meshtastic 2.7.15): NodeInfo y mensajes a todos
   en los dos sentidos, ACK implícito.
   ✅ **Mensajes directos con clave pública (PKI)** con nodos oficiales, en los dos sentidos y con ACK.
   ✅ **Almacén en nodos elegidos** (`-D`): historial, entrega a la app al conectarse, directos pendientes.
   ✅ **Mensajes de un toque** (formato v1, `toque.h`): 36 % menos tiempo en el aire que el mismo aviso en texto.
   ✅ **Configuración desde la app** (AdminMessage) y guardado con `-S`.
2. **Heltec V3** (SX1262) y **Bluetooth LE** en el módem.
3. **Equipo todo en uno:** núcleo en el mismo chip que el módem. Primero un **T-Deck** (pantalla y teclado), después
   una Heltec con botonera.
4. **Repetidor con Raspberry Pi** (Pi + Heltec + batería) con `nodod`.

## 7. Riesgos
- **Seguir el ritmo de Meshtastic:** el protocolo cambia entre versiones (cifrado con clave pública, siguiente
  salto…). Hay que fijar una versión de referencia y revisar en cada versión nueva.
- **App móvil:** es el trabajo más grande; mientras tanto, la API TCP permite usar la app oficial.
- **Consumo:** el host tiene que estar despierto para retransmitir. Un repetidor con Pi gasta mucho más que un nodo
  Meshtastic normal: dimensionar batería y panel solar.
- **Tiempos de retransmisión:** si la ventana de contienda no se resuelve bien en el módem, la red funciona peor que
  con nodos normales.

## 8. Preguntas abiertas
- Qué equipos todo en uno se soportan primero (T-Deck, T-Beam, T-Echo…).
- Telemetría, traceroute, waypoints y canales AEAD.
- Número de nodo a partir de la clave pública.
