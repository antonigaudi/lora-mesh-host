# Núcleo compatible con MeshCore (`mcd`)

Escrito del 04 al 05-12-2026. Objetivo: un segundo núcleo, **compatible por aire con MeshCore**, con la misma arquitectura
que el de Meshtastic (módem tonto + núcleo C en el host + `nodod` con dos puertas) y **sin tocar el módem**.

Versión de referencia: **MeshCore v1.19.0** (`FIRMWARE_VER_CODE` 14), commit `a2921870` del 03-12-2026
(`github.com/meshcore-dev/MeshCore`). Lo que sigue está leído en ese código (`src/`, `src/helpers/BaseChatMesh.cpp`,
`examples/companion_radio/MyMesh.cpp`, `docs/`). Lo marcado **(verificar)** no se ha comprobado todavía.
Licencia de MeshCore: MIT (su Ed25519, `lib/ed25519`, es zlib). Las dos se pueden usar dentro de nuestro GPL-3.0.

## 1. Resumen
- **Sí encaja en nuestra arquitectura.** MeshCore ya separa radio y lógica (`Dispatcher` / `Mesh` / `BaseChatMesh`),
  e incluso tiene un firmware "módem KISS". Nuestro protocolo módem ↔ host ya da todo lo que necesita: paquete crudo
  de hasta 255 bytes, RSSI, SNR × 4, CAD, ventana aleatoria y duty cycle.
- **El módem no cambia.** Sólo cambia el `CONFIG` que le manda el núcleo (frecuencia, BW, SF, palabra de
  sincronización, preámbulo). El aire virtual sirve tal cual: separa las redes por (frecuencia, BW, SF, sync).
- **Un nodo habla un protocolo cada vez.** MeshCore y Meshtastic usan otra frecuencia, otro ancho de banda y otra
  palabra de sincronización: una radio no puede escuchar las dos redes a la vez. Para unirlas hacen falta dos módems
  (ver 6.1).
- Lo nuevo de verdad: **Ed25519** (firmas de los anuncios), **enrutado por camino** (no sólo inundación) y el
  **protocolo de las apps de MeshCore** ("companion"), que es binario y no usa protobuf.

## 2. Protocolo por aire de MeshCore

### Radio
| | MeshCore (EU/UK "narrow", por defecto en el código) | Meshtastic EU_868 LongFast (lo nuestro) |
|---|---|---|
| Frecuencia | 869,618 MHz | 869,525 MHz |
| BW / SF / CR | 62,5 kHz / SF8 / 4-5 **(verificar CR** en el preset de la app: algunos usan CR8) | 250 kHz / SF11 / 4-5 |
| Sincronización | 0x12 (privada de RadioLib) | 0x2B |
| Preámbulo | 32 símbolos con SF ≤ 8, 16 con SF ≥ 9 | 16 |
| Sub-banda | 869,587–869,649 MHz: cabe en 869,4–869,65 (10 %, 500 mW) | la misma |

Los presets oficiales no están en el firmware: la app los baja de `api.meshcore.nz`. El canal ocupa casi hasta el
borde de la sub-banda (869,649 de 869,650): nuestro módem lo acepta, pero un error de frecuencia del cristal de la
Heltec V2 lo puede sacar unos kHz **(verificar** con un analizador o, al menos, con el `freq_err` de los RX).

### Paquete
```
cabecera u8 | [códigos de transporte 2×u16] | path_len u8 | camino | carga (≤ 184)
```
- **Cabecera** `VVPPPPRR`: R = ruta (0 inundación con códigos, 1 inundación, 2 directo, 3 directo con códigos),
  P = tipo de carga, V = versión de carga (sólo la 1).
- **path_len:** bits 0-5 = número de saltos, bits 6-7 = tamaño de cada hash − 1 (1, 2 o 3 bytes; lo de 2 y 3 es
  nuevo). Camino de 64 bytes como mucho.
- Tipos de carga: REQ 0, RESPONSE 1, TXT_MSG 2, ACK 3, ADVERT 4, GRP_TXT 5, GRP_DATA 6, ANON_REQ 7, PATH 8,
  TRACE 9, MULTIPART 10, CONTROL 11, RAW_CUSTOM 15.
- Enteros en little-endian.

### Identidad y cifrado
- **Cada nodo es una clave Ed25519.** No hay número de nodo: el "hash" del nodo es el primer byte (o 2-3) de su clave
  pública. Con 1 byte hay choques: al recibir se prueba a descifrar con todos los contactos de ese hash.
- **Anuncio (ADVERT):** clave pública (32) + hora unix (4) + firma Ed25519 (64) + datos (≤ 32: tipo, lat/lon × 1e6
  opcional, nombre). Se descarta si la firma no cuadra o si la hora no es mayor que la del último anuncio de ese
  nodo (contra repeticiones). **Hace falta reloj.**
- **Clave compartida entre dos nodos:** X25519 con las mismas claves Ed25519 (la pública se pasa de Edwards a
  Montgomery). Se usa **tal cual**, sin SHA-256 (al revés que Meshtastic).
- **Cifrado:** AES-128 en **ECB** con los 16 primeros bytes del secreto y relleno con ceros, más un **MAC de 2 bytes**
  (HMAC-SHA256 con los 32 bytes del secreto, truncado). Es lo mismo en directos y en canales.
- **Canales:** secreto de 16 o 32 bytes; hash del canal = primer byte de SHA-256(secreto). Canal "Public" con la clave
  `izOH6cXN6mrJ5e26oRXNcg==`. Canales "#nombre": clave = SHA-256("#nombre") truncada a 16 **(verificar**: lo hace la
  app, no el firmware). El texto de canal va como `"nombre: mensaje"` **sin firma**: cualquiera con la clave puede
  poner el nombre que quiera.

Nota de seguridad: ECB + MAC de 2 bytes es más débil que el AES-CCM de los
directos de Meshtastic. Sirve para avisos; no prometer más.

### Mensajes
- **TXT_MSG (directo):** `hash destino | hash origen | MAC | cifrado(hora u32, tipo<<2 | intento, texto)`.
  Hasta 160 bytes de texto. ACK = 4 primeros bytes de SHA-256(hora + tipo + texto + clave pública del que envía).
- **GRP_TXT / GRP_DATA (canal):** `hash canal | MAC | cifrado(...)`. GRP_DATA lleva un tipo de 16 bits: FF00-FFFF
  libre para pruebas; para publicar hay que pedir un número (`docs/number_allocations.md`). **Aquí irían los toques.**
- **REQ / RESPONSE / ANON_REQ:** peticiones a repetidores y salas (estado, telemetría, vecinos, entrar con contraseña).

### Enrutado (distinto de Meshtastic)
1. El primer mensaje a alguien va **por inundación**: cada repetidor añade su hash al camino.
2. El destinatario contesta con un **PATH** (cifrado) que lleva el camino de vuelta y, dentro, el ACK.
3. Desde entonces se manda **en directo** con ese camino: sólo retransmite el nodo cuyo hash va primero, y se quita
   del camino. Si falla, la app borra el camino (`RESET_PATH`) y vuelve a inundar.
- Duplicados: 8 bytes de SHA-256(tipo + carga), 160 recordados. No se cancela una retransmisión al oír a otro.
- Retardo de retransmisión: aleatorio entre 0 y 5 × (tiempo de aire × 0,5) en inundación y × 0,3 en directo
  (repetidor). Prioridad: directo > los más cercanos > anuncios.
- **El nodo "companion" (el del móvil) no retransmite** por defecto; sólo los repetidores.
- Repetidores: inundaciones de hasta 64 saltos (8 los anuncios), "regiones" con códigos de transporte
  (HMAC de la carga con la clave de la región). Duty cycle propio del 50 % (`airtime_factor` 1,0): **nuestro módem lo
  deja en el 10 % por hora**, como exige la sub-banda.
- **Los reintentos de los directos los hace la app** (campo "intento"), no el firmware. En nuestro núcleo los haríamos
  nosotros, como con Meshtastic.

## 3. Protocolo de las apps de MeshCore ("companion")
El equivalente a nuestra `api_mt.c`. Binario, sin protobuf, little-endian.
- **Marco** por USB y por TCP (**puerto 5000** en las placas con WiFi): app → nodo `'<'` + longitud u16 + trama;
  nodo → app `'>'` + longitud u16 + trama. Tramas de 176 bytes como mucho. Por Bluetooth LE: servicio Nordic UART
  (`6E400001-…`), una trama por escritura/notificación.
- **Órdenes** (67): `APP_START`, `DEVICE_QUERY`, `SEND_TXT_MSG`, `SEND_CHANNEL_TXT_MSG`, `GET_CONTACTS`,
  `SYNC_NEXT_MESSAGE`, `GET/SET_CHANNEL`, `SET_RADIO_PARAMS`, `SET_ADVERT_NAME`, `SEND_SELF_ADVERT`,
  `SET_DEVICE_TIME`, `RESET_PATH`, `ADD_UPDATE_CONTACT`, `EXPORT/IMPORT_PRIVATE_KEY`, `SEND_LOGIN`, `SEND_TRACE_PATH`…
- **Respuestas** (0-29) y **avisos** (0x80-0x90): `MSG_WAITING`, `SEND_CONFIRMED` (ACK + tiempo de ida y vuelta),
  `ADVERT`/`NEW_ADVERT`, `PATH_UPDATED`, `LOG_RX_DATA`…
- **Mensajes guardados en el nodo:** lo recibido va a una cola (16 en el firmware) y la app lo pide con
  `SYNC_NEXT_MESSAGE` tras el aviso `MSG_WAITING`. Encaja con nuestro almacén (`-D`).
- **Apps que lo hablan:** la app oficial de MeshCore (Android/iOS), MeshCore Open, `meshcore.js`, `meshcore_py` y
  `meshcore-cli` (Python, por TCP: sirven para las pruebas automáticas, como la librería de Meshtastic en `test-api`).

## 4. Cómo encaja en lo nuestro

| Meshtastic | MeshCore | Qué se reutiliza |
|---|---|---|
| `nucleo/src/nucleo.c` + `nucleo.h` | `meshcore/nucleo/mc.c` + `mc.h` | `nucleo_io_t` (+ hora unix), `modem_proto`, tiempo de aire |
| `cripto.c` (SHA-256, HMAC, X25519, AES-CCM) | `meshcore/nucleo/mc_cripto.c`: **SHA-512, Ed25519** (firmar y verificar, de TweetNaCl, dominio público), paso Edwards → Montgomery, AES-128-ECB | se enlaza `cripto.c` (SHA-256, HMAC, X25519) y tiny-AES sin cambiarlos |
| `api_mt.c` (ToRadio/FromRadio, TCP 4403) | `meshcore/nucleo/api_mc.c` (companion, TCP 5000) | mismo esquema: sin transporte, sirve igual por BLE |
| `config.c` | `meshcore/nucleo/mc_config.c` (nombre, radio, canales, rol) | la idea y la opción `-S` |
| `toque.h` en PRIVATE_APP | toques en **GRP_DATA** (tipo FF00 al probar, pedir número antes de publicar) | `toque.c` entero (el formato no cambia) |
| `nodod` (JSON por socket + TCP 4403) | **`mcd`**, servicio aparte (JSON por socket + TCP 5000) | el esqueleto de `nodod` (E/S, clientes, JSON), copiado |
| `almacen.c` | `meshcore/servicio/mc_almacen.c` + cola de `SYNC_NEXT_MESSAGE` | la idea (el de Meshtastic guarda números de nodo y protobuf) |
| `simulador/aire.py` | sin cambios | entero |

### Servicio aparte: `mcd` (decidido el 04-12-2026)
MeshCore va en **su propio servicio**, separado de `nodod`. **No se toca nada de lo de Meshtastic** (`nucleo/`,
`servicio/`, sus pruebas): sólo se reutilizan, sin cambiarlos, `comun/` (protocolo del módem, sub-bandas),
`nucleo/src/cripto.c`, tiny-AES y `nucleo/src/toque.c`.

```
nodo/
  comun/                     compartido (sin cambios)
  nucleo/  servicio/         Meshtastic: nodod (sin cambios)
  meshcore/
    nucleo/                  mc.c, mc.h, mc_cripto.c, api_mc.c, mc_config.c   (C99, sin memoria dinámica)
    servicio/                mcd.c, mc_almacen.c, mcd.service
    tests/                   pruebas propias
    Makefile                 make -C meshcore, make -C meshcore test
```

| | `nodod` (Meshtastic) | `mcd` (MeshCore) |
|---|---|---|
| Socket de nuestras apps | `$XDG_RUNTIME_DIR/nodo.sock` | `$XDG_RUNTIME_DIR/meshcore.sock` |
| Apps oficiales | TCP 4403 (apps de Meshtastic) | TCP 5000 (apps de MeshCore) |
| Estado (clave, historial, config.) | `~/.local/state/nodo/` | `~/.local/state/meshcore/` (clave Ed25519 de 64 bytes) |
| Servicio de systemd | `nodod.service` | `mcd.service` |

- **Los dos a la vez:** cada uno abre su placa en exclusiva (como ya hace `nodod`), así que en la misma Pi o PC
  pueden ir los dos con **dos Heltec**. Con una sola placa, uno u otro.
- **Una caída o un cambio en uno no afecta al otro**, y cada uno se prueba y se publica por su lado.
- **Misma API JSON que `nodod`** (decidido el 04-12-2026): mismas órdenes, mismos campos y mismos eventos
  ([SERVICIO.md](SERVICIO.md)), sólo cambia el socket. Así nuestras apps y `clientes/nodo_cli.py` (`--socket`) sirven para las
  dos redes sin cambios.
  - **Identificador de nodo:** MeshCore no tiene número de nodo; `mcd` usa los 4 primeros bytes de la clave pública
    con el mismo formato (`"!a1b2c3d4"`). Si dos contactos coincidieran en esos 4 bytes (muy raro), la orden da error
    y se puede usar la clave entera en `"public_key"`.
  - `"to":"^all"` + `"channel"` = mensaje de canal (GRP_TXT); `"to":"!a1b2c3d4"` = directo (TXT_MSG).
  - `ack`: mismo evento; `error` con los mismos códigos (0 entregado, 5 sin respuesta tras los reintentos,
    9 duty cycle). `id` es el de `mcd` (en el aire va el código de 4 bytes de MeshCore).
  - Lo que no existe en MeshCore se contesta con error (`send_position` como paquete aparte: en MeshCore la posición
    va en el anuncio) y lo nuevo va en órdenes y eventos añadidos (`advert`, `path`, `reset_path`), sin cambiar las
    que ya hay.

Tiempos con nuestro módem: el retardo de MeshCore se pasa como ventana aleatoria (`TX` con 0 ranuras fijas y
`5·t / ranura` aleatorias; ranura de 16,8 ms con SF8/62,5). La cola del módem es FIFO de 8: para respetar las
prioridades de MeshCore el núcleo guarda los paquetes y le da al módem uno o dos cada vez.

## 5. Fases (cada una con su prueba sin hardware, como hasta ahora)
1. ✅ **Criptografía** (hecho el 04-12-2026, `meshcore/nucleo/mc_cripto.c`, `mc_aes128.c`): SHA-512, Ed25519
   (claves de 64 bytes como MeshCore, firmar, verificar), clave compartida (Edwards → Montgomery + X25519 de
   `cripto.c`), cifrado AES-128-ECB + MAC de 2 bytes, hash de canal y "#canales".
   Prueba: `make -C meshcore test` (`tests/test_mc_cripto.c`): RFC 8032, el par de claves de prueba de
   `Identity.cpp`, y claves, clave compartida y cifrados calculados aparte con libsodium (PyNaCl) y `cryptography`.
   El canal Public sale con hash 0x11.
2. ✅ **Núcleo básico** (hecho el 05-12-2026, `meshcore/nucleo/mc.c`, `mc.h`): leer y armar paquetes, anuncios
   firmados, contactos, canal Public y "#canales" (texto y datos), duplicados (SHA-256 del tipo y la carga, 160),
   cola de salida con prioridad y retardo aleatorio de MeshCore (de uno en uno al módem), repetidor (inundación con
   límite de saltos, directo quitándose del camino). Prueba: `meshcore/tests/test_mc.c` (`make -C meshcore test`):
   varios nodos en el mismo proceso, anuncios falsos o repetidos, paquetes mal formados, quién repite, y un anuncio
   y un texto de Public armados en Python (PyNaCl + `cryptography`) como vectores de fuera.
3. ✅ **Directos con ACK y caminos** (05-12-2026, en `mc.c`): inundación → PATH (con el ACK dentro) → PATH recíproco
   → directo. 3 intentos (el último vuelve a inundar y olvida el camino, como RESET_PATH en la app de MeshCore).
   En los de canal, "ACK implícito" al oír a un repetidor reenviarlo. Prueba: A - R - C en `test_mc.c`.
4. ✅ **Servicio `mcd`** (05-12-2026, `meshcore/servicio/mcd.c`, `mcd.service`): ver el apartado 7.
   Prueba: `make -C meshcore test-red` (`tests/test_mcd.py`): A - R - C en el aire virtual con la API JSON.
5b. ✅ **API de Meshtastic en `mcd`** (05-12-2026, `meshcore/servicio/api_mc_mt.c`): ver el apartado 7.
   Prueba: `make -C meshcore test-api PYTHON=<python con meshtastic>` con la librería oficial de Meshtastic.
5. **`api_mc.c`** (TCP 5000), para las apps de MeshCore. Prueba: `meshcore_py` / `meshcore-cli` contra `mcd`, como `test_api_mt.py`.
   Después, la app oficial de MeshCore por WiFi.
6. **Por aire con un nodo MeshCore de verdad** (grabar el firmware companion o repetidor de MeshCore en una segunda
   placa; la Heltec V2 está soportada por MeshCore). Anuncios, canal y directos en los dos sentidos.
7. ~~Toques por GRP_DATA, rol repetidor~~ (hechos con las fases 2 y 4). Queda lo que se pida: trace, entrar en
   repetidores y salas, regiones, hashes de 2-3 bytes al enviar.

Tamaño estimado: núcleo como `nucleo.c` (~1200 líneas), API como `api_mt.c` (~1000), criptografía ~400.

## 6. Decisiones abiertas
1. ~~Un protocolo por nodo o pasarela~~. Decidido (04-12-2026): **servicios separados** (`nodod` y `mcd`). Una
   **pasarela Meshtastic ↔ MeshCore** sería un tercer programa pequeño, conectado a los
   dos sockets JSON (dos Heltec en la Pi), sin cambiar ninguno de los dos servicios. Queda para más adelante.
2. ~~Apps de Meshtastic sobre MeshCore~~. Decidido (04-12-2026): **`mcd` ofrece también la API de Meshtastic (TCP; 4404 por
   defecto para no chocar con `nodod`)**
   para que las apps de Meshtastic usen la red MeshCore, traduciendo nodos (`!` + 4 bytes de la clave),
   canales, texto, toques y ACK. Lo propio de MeshCore (caminos, salas, repetidores) sólo por `api_mc.c` (TCP 5000).
   Va después de la fase 5 (nueva fase 5b). Ojo: `api_mt.c` está escrito sobre `nucleo_t` de Meshtastic; para `mcd`
   hará falta una capa de traducción propia en `meshcore/` (sin tocar `api_mt.c`).
3. ~~Rol por defecto~~. Decidido (05-12-2026): **cliente** (no retransmite), como el companion de MeshCore;
   `mcd -R repeater` en la Pi de un repetidor.
4. **Reloj:** MeshCore lo necesita (anuncios y ACK). En la Pi y el móvil no hay problema; en un aparato con botones
   sin GPS ni RTC habría que tomar la hora del último anuncio oído (como hace `bootstrapRTCfromContacts`).

## 7. Cómo se usa `mcd` (05-12-2026)
```bash
make -C meshcore                                    # build/mcd y las pruebas
meshcore/build/mcd -d /dev/ttyUSB1 -n "Puesto 7" -C "#caza"         # cliente; Public + #caza
meshcore/build/mcd -d /dev/ttyUSB1 -n "Repe Cerro" -R repeater -L 41.1,1.2 -D on
python3 clientes/nodo_cli.py --socket $XDG_RUNTIME_DIR/meshcore.sock ...   # el mismo cliente que con nodod
```
- **Estado** en `~/.local/state/meshcore/` (`-E`): `clave` (privada de 64 bytes de MeshCore, base64, 600; se crea la
  primera vez) y `contactos` (con su camino: tras reiniciar se sigue mandando en directo). `-D on`: historial.
- **Radio** por defecto la de MeshCore en Europa: 869,618 MHz, 62,5 kHz, SF8, CR 4/5, sync 0x12, preámbulo 32,
  14 dBm (`-f -b -S -P`). Anuncio por inundación al arrancar (2-15 s al azar) y cada 12 h (`-A`).
- **API JSON** (la de [SERVICIO.md](SERVICIO.md)), con estas diferencias:
  - Los nodos son `"!a1b2c3d4"` = 4 primeros bytes de su clave pública; `public_key` (hex o base64) si hay dos iguales.
  - `"to":"^all"` + `channel` = mensaje de canal; `"!id"` = directo (siempre con ACK de MeshCore).
  - En los de canal MeshCore no dice quién lo manda, sólo el nombre que pone delante: `from_name`, y `from` si un
    único contacto se llama así (si no, `null`). El nombre no va firmado.
  - `nodeinfo` sale de los anuncios (`node_type`: chat, repeater, room, sensor; `lat`/`lon` si la lleva, y además un
    evento `position`). `path` cuando se aprende o se olvida un camino.
  - `send_toque` sólo a `^all` (GRP_DATA tipo 0xFF7A, rango de pruebas de MeshCore: **hay que registrar un número**
    antes de publicarlo, `docs/number_allocations.md` de MeshCore). Lleva delante los 4 bytes del remitente.
  - `send_position` da error: en MeshCore la posición va en el anuncio → orden `advert` (`lat`, `lon`, `flood`).
  - Nuevas: `advert`, `reset_path`. No hay `outbox` (todavía).
  - Todos los eventos llevan `"network":"meshcore"`.
- **API de Meshtastic** (`-T`, por defecto 127.0.0.1:4404; `0.0.0.0:4404` para el móvil, SIN contraseña): las apps
  de Meshtastic ven la red MeshCore como si fuera Meshtastic. Versión `2.8.4.meshcore` (la app pone
  "MC" y "Conversaciones · MeshCore"). Contactos → nodos; texto de canal ↔ GRP_TXT (sin el "nombre: " delante; un
  remitente que no es contacto sale como un nodo `!4d......` con ese nombre); directo ↔ TXT_MSG; PRIVATE_APP
  (toques, dibujos) y WAYPOINT ↔ GRP_DATA (0xFF7A / 0xFF08) con el remitente delante; la posición del móvil va al
  anuncio. En directo sólo texto. Cambiar nombre y canales desde la app funciona (`#nombre` sin clave = canal
  público de MeshCore por nombre); la radio, no (se pone con las opciones de `mcd`).
- **Chats separados:** las apps de Meshtastic guardan una base de datos por cada nodo al que se conectan, así que con
  `mcd` (otro puerto u otro equipo) los nodos y los chats son otros, aparte de los de `nodod`.
- **Sin probar por radio** con un nodo MeshCore de verdad (fase 6): todo lo anterior está probado en el aire virtual.
  `meshcore/herramientas/escuchar.py` sirve para oír una red MeshCore real con el módem, sin núcleo.
