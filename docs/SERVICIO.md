# Servicio `nodod` y su API: cómo se conectan las apps

Dos puertas, a la vez y sobre el mismo nodo:
- **Socket Unix con JSON** (este documento): para nuestras apps.
- **API de cliente de Meshtastic por TCP** (puerto 4403): para las **apps oficiales de Meshtastic** (ver al final).

`nodod` es el **único** programa que abre el puerto serie del módem (lo bloquea en exclusiva) y lleva el núcleo.
Las apps se conectan a un **socket Unix** y hablan con **una línea JSON por mensaje**. Pueden conectarse hasta 16 apps
a la vez sin pisarse: cada una recibe sus respuestas y todas reciben los eventos.

- Socket: `$XDG_RUNTIME_DIR/nodo.sock` (o `/tmp/nodo-<uid>.sock`), permisos 0660.
- Si una app no lee y se le acumulan más de 64 KB, se la desconecta para no frenar a las demás.

## Órdenes (app → servicio)
Todas admiten `"req"`: el servicio lo devuelve tal cual en la respuesta para saber a qué orden corresponde.

| Orden | Campos | Respuesta |
|---|---|---|
| `send_text` | `text`, `to` (`"^all"` o `"!c4aabbcc"`), `channel` (0), `want_ack` (false) | `{"ok":true,"id":N}`; el resultado llega después como evento `tx_result` y, con `want_ack`, `ack` |
| `send_toque` | `codigo` (1–26), `puesto`, `especie`, `cantidad`, `perro`, `contesta`, `sexo`, `modalidad`, `lat`+`lon` (obligatorios en la emergencia), `reply_id`, `to` (`^all`), `channel`, `want_ack` | `{"ok":true,"id":N,"bytes":n}`; los avisos para todos (fin, emergencia, persona localizada) llevan además `text_id` (respaldo de texto) y confirmación. Formato en [TOQUES.md](TOQUES.md) |
| `send_position` | `lat`, `lon`, `alt`, `channel` | `{"ok":true,"id":N}` |
| `info` | — | `ready`, `node`, nombres, `freq_hz`, `preset`, `role`, `hop_limit`, `channel_util` |
| `nodes` | — | lista de nodos oídos |
| `status` | — | `{"ok":true}`; el estado llega como evento `status` |
| `history` | `since` (seq), `limit` (50, máx. 500), `peer` (`"!c4aabbcc"`) | con `-D`: últimos mensajes guardados (`seq`, `t`, `dir` rx/tx, `text` o `payload`) |
| `outbox` | — | con `-D`: directos pendientes de confirmar |
| `outbox_del` | `id` | con `-D`: quita un directo pendiente |
| `forget` | `to` (`"!c4aabbcc"`) | olvida el nodo y su clave pública (si se ha reinstalado y trae claves nuevas) |
| `subscribe` | `packets` (true/false) | recibir o no el evento `packet` (todo lo que se oye) |

## Eventos (servicio → todas las apps)
`ready`, `modem_error`, `error`, `text`, `toque` (mensaje de un toque: `toque` con los datos, `text` en español, `reply_id`), `nodeinfo`, `position`, `packet` (sólo con `subscribe`), `tx_result`, `ack`, `status`, `log`; con `-D`, además `outbox_expired` y `outbox_dropped`.

`ack`: `id` del mensaje, `from` (quién confirma), `error` (Routing.Error de Meshtastic: 0 entregado, 5 sin respuesta tras
los reintentos, 9 duty cycle) e `implicit` (true si la confirmación es haber oído a otro nodo retransmitirlo).
Los eventos de paquete llevan `from`, `to`, `id`, `rssi`, `snr`, `hop_limit`, `hop_start`, `channel`, `portnum`.

Ejemplo:
```
→ {"cmd":"send_text","text":"Pieza abatida en el puesto 4","to":"^all","req":"a1"}
← {"req":"a1","ok":true,"id":2864434397}
← {"event":"tx_result","id":2864434397,"status":"sent","airtime_ms":395}
← {"event":"text","from":"!12345678","to":"^all","id":3405691582,"rssi":-80,"snr":6.00,"hop_limit":3,"hop_start":3,"channel":0,"portnum":1,"text":"Recibido"}
```
Cliente de ejemplo: `clientes/nodo_cli.py`. Desde la consola también vale `socat`:
```bash
echo '{"cmd":"info","req":"1"}' | socat - UNIX-CONNECT:$XDG_RUNTIME_DIR/nodo.sock
```

## Opciones de `nodod`
| Opción | Qué hace |
|---|---|
| `-d /dev/ttyUSB0` \| `tcp://host:puerto` | Módem por USB-serie o por TCP (aire virtual, módem en otra máquina) |
| `-s socket` | Ruta del socket Unix de la API JSON |
| `-n` / `-c` | Nombre largo y corto del nodo |
| `-p preset` | `longfast` (por defecto), `longslow`, `longmod`, `mediumslow`, `mediumfast`, `shortslow`, `shortfast`, `shortturbo` |
| `-r eu868` \| `eu433` | Región |
| `-R client` \| `client_mute` \| `router` | Rol en la retransmisión |
| `-H saltos` / `-P dBm` | Límite de saltos y potencia pedida (el módem la recorta a lo legal) |
| `-C nombre` / `-k psk` | Nombre y clave del canal 0 (base64 como la da la app; `AQ==` = la de por defecto) |
| `-T [host:]puerto` \| `off` | API de cliente de Meshtastic (por defecto `127.0.0.1:4403`) |
| `-K fichero` \| `off` | Clave privada del nodo (PKI) |
| `-D carpeta` \| `on` | Almacén (ver abajo) |
| `-S fichero` \| `on` | Guarda lo que se cambie desde la app y lo carga al arrancar, por encima de `-n -c -p -r -R -H -P -C -k` |
| `-L lat,lon[,alt]` | Posición fija del nodo (repetidor, refugio): manda sobre el GPS que comparta la app |
| `-v` | Más mensajes por la salida de error |

## Almacén (`-D`): sólo en los nodos elegidos
`nodod -D carpeta` (o `-D on` = `~/.local/state/nodo`) activa el almacén en un repetidor, refugio o base. Por defecto
está desactivado. **Nada de lo guardado se vuelve a difundir por la radio**: se entrega a quien se conecta a este nodo.

- **Historial** (`historial`, una línea por mensaje): textos, puntos (waypoints) y mensajes de un toque (`PRIVATE_APP`),
  oídos o enviados. Se guardan los últimos 4000; orden `history`.
- **Entrega a la app de Meshtastic al conectarse:** lo que llegó mientras no había ninguna conectada (para este nodo o
  para todos), una sola vez (`estado` guarda hasta dónde).
- **Directos pendientes** (`pendientes`): un directo propio con `want_ack` que falla (`MAX_RETRANSMIT`, el destino no
  tiene nuestra clave, o no tenemos la suya) se guarda y se reintenta cuando se vuelve a oír al destinatario (como
  mucho uno cada 30 s; 10 min si un vecino ya lo había repetido). Si llega la confirmación, las apps JSON reciben
  `{"event":"ack","id":<id original>,...}` y la app de Meshtastic la confirmación del destinatario con el id original.
  Caduca a los 7 días u 8 intentos (evento `outbox_expired`); un error definitivo da `outbox_dropped`.

## Mensajes directos cifrados con clave pública (PKI)
Como Meshtastic desde la 2.5: cada nodo tiene un par de claves Curve25519 y los directos van cifrados de extremo a
extremo (AES-256-CCM con la clave compartida X25519 + SHA-256). Los mensajes a todos siguen yendo con la clave del canal.

- **Clave del nodo:** `-K fichero` (por defecto `~/.local/state/nodo/clave`, base64, permisos 600). Se crea la primera vez.
  Es la identidad del nodo: si se pierde, los demás rechazan la NodeInfo nueva hasta que lo olviden. `-K off` = sin PKI.
- La clave pública va en la NodeInfo; `info`, `nodes` y el evento `nodeinfo` la dan en `public_key` (base64).
  Si un nodo conocido aparece con otra clave, el evento lleva `"key_mismatch":true` y se ignora (orden `forget`).
- Los paquetes recibidos así llevan `"pki":true`.
- Sin la clave del destino no se manda un directo (`send_text` da error): hay que haber oído antes su NodeInfo.
- Los ACK de los directos llevan la prueba de entrega (`ack_proof`) como el firmware 2.8.
- Si llega un directo cifrado de un nodo cuya clave no tenemos, se contesta NAK `PKI_UNKNOWN_PUBKEY`; el nodo oficial
  reenvía entonces su NodeInfo.
- Comprobado por aire con un XIAO ESP32-S3 (Meshtastic 2.7.15): directos en los dos sentidos con ACK.

## Apps oficiales de Meshtastic (API de cliente, TCP 4403)
`nodod` habla también la API de cliente de Meshtastic 2.8.4 (protobufs `ToRadio` / `FromRadio` con el marco de
StreamAPI: `0x94 0xC3` + longitud de 16 bits + mensaje). Las apps de Meshtastic lo ven como un nodo Meshtastic normal.
El código está en `nucleo/src/api_mt.c` (sin transporte: servirá igual por Bluetooth en el ESP32).

```bash
./build/nodod -d /dev/ttyUSB0 -n "Base" -c BASE                    # API en 127.0.0.1:4403 (sólo este equipo)
./build/nodod -d /dev/ttyUSB0 -n "Base" -c BASE -T 0.0.0.0:4403     # para el móvil por WiFi
meshtastic --host 127.0.0.1 --info                                  # CLI oficial (pip install meshtastic)
meshtastic --host 127.0.0.1 --sendtext "hola" --ack
```
- **App de Android:** añadir el nodo por IP (la del equipo con `nodod`) con `-T 0.0.0.0:4403`. **Ojo:** la API no tiene
  contraseña (igual que la de Meshtastic): cualquiera en esa red puede usar el nodo. Sólo en redes de confianza.
- `-T off` la desactiva.

**Qué funciona** (comprobado con la librería oficial de Python, `make test-api`): conexión y configuración inicial
(nodo, metadatos, canales, configuración, lista de nodos), enviar y recibir texto y posición, mensajes directos
entre nodos nuestros, confirmaciones como Meshtastic (ACK implícito al oír la retransmisión, ACK del destino en los directos, reintentos: 3 en
difusión y 5 en directos, fallo `MAX_RETRANSMIT`), estado de la cola y latido, y **configurar el nodo desde la app** (AdminMessage: nombre, radio, rol y canales;
se guarda con `-S`, `make test-admin`).

**Qué falta todavía:**
- Telemetría, traceroute, waypoints y el resto de módulos.
- Bluetooth: necesita el núcleo dentro del ESP32 (modo todo en uno).
