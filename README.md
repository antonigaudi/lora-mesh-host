<div align="center">

# lora-mesh-host

**Prueba de concepto: un solo firmware de módem LoRa y los protocolos en el host.<br>
Meshtastic, MeshCore y (próximamente) Reticulum desde la misma app.**

🇪🇸 Español · [🇬🇧 English](README.en.md)

![Licencia: GPL-3.0](https://img.shields.io/badge/licencia-GPL--3.0--or--later-blue?style=for-the-badge)
![C99](https://img.shields.io/badge/núcleos-C99_portable-555?style=for-the-badge)
![Estado: PoC](https://img.shields.io/badge/estado-prueba_de_concepto-yellow?style=for-the-badge)

![Meshtastic 2.8.4](https://img.shields.io/badge/Meshtastic_2.8.4-probado_por_radio-67EA94?style=flat-square)
![MeshCore 1.19](https://img.shields.io/badge/MeshCore_1.19-probado_en_simulador-2D9CDB?style=flat-square)
![Reticulum](https://img.shields.io/badge/Reticulum-planificado-lightgrey?style=flat-square)
![Heltec V2](https://img.shields.io/badge/módem-Heltec_V2_(SX1276)-orange?style=flat-square)

[Arquitectura](docs/ARQUITECTURA.md) · [API del servicio](docs/SERVICIO.md) · [Protocolo del módem](docs/PROTOCOLO_MODEM.md) · [MeshCore](docs/MESHCORE.md) · [Mensajes de un toque](docs/TOQUES.md) · [Simulador](docs/SIMULADOR.md)

</div>

## La idea
Hoy cada red LoRa en malla trae **su propio firmware**. Meshtastic, MeshCore y el RNode de Reticulum hacen lo mismo
con la radio, pero cada uno mete en el microcontrolador su protocolo, su cifrado, sus rutas, su lista de nodos y su
API para el móvil. Cambiar de red obliga a **regrabar la placa**, cada mejora es otra actualización de firmware y todo
tiene que caber en la RAM y la flash de un MCU.

Este proyecto prueba **otra forma de repartir el trabajo**:

| | Firmware tradicional | lora-mesh-host |
|---|---|---|
| Qué hace la placa | Todo: radio, protocolo, cifrado, rutas, nodos, API de la app | **Sólo la radio**: enviar, recibir, escuchar antes de transmitir y cumplir la norma |
| Dónde va el protocolo | En el MCU, un firmware por red | En el **host** (PC, Raspberry Pi y, más adelante, el móvil), un núcleo en C por red |
| Cambiar de red | Regrabar | **Arrancar otro servicio** con la misma placa |
| Apps | Una app por red | **La misma API** para todas las redes |
| Límites | RAM y flash del MCU | Los del host |
| Probar una red entera | Varias placas | **Aire virtual**, sin hardware |

El firmware del módem tiene **unas 400 líneas** (más unas 280 del protocolo módem ↔ host, compartido con el host) y
**no sabe nada de ninguna red**. El host le manda la frecuencia, el ancho de banda, el SF, la palabra de
sincronización y el preámbulo, y luego le pasa paquetes crudos. Lo que la placa sí hace, conecte quien conecte, es
**hacer cumplir la norma** (sub-banda, potencia máxima y duty cycle de EU868). Así un fallo en el host no puede
sacarla de la ley.

> [!NOTE]
> **Inspirado en el RNode de Reticulum.** La idea no es nueva: es la estructura del
> [RNode](https://unsigned.io/rnode/) de [Reticulum](https://reticulum.network/), de Mark Qvist. En el RNode, la placa
> es un módem LoRa que el host configura (frecuencia, ancho de banda, SF, potencia) y que sólo pasa paquetes, y toda la
> pila de red corre en el ordenador. Este proyecto lleva esa misma separación a Meshtastic y MeshCore, que hoy meten
> todo en el firmware. Lo que cambia respecto al RNode: un protocolo módem ↔ host propio (tramas COBS + CRC16 en vez
> de KISS), y un módem que además hace cumplir la norma de EU868 y aplica la ventana de contienda que el host le pide
> (escuchar antes de transmitir con ranuras fijas y aleatorias), porque Meshtastic y MeshCore la necesitan. No usa
> código de Reticulum ni del RNode.

```
                         ┌─────────────── HOST (Linux / Raspberry Pi) ───────────────┐
  tus apps ── JSON ────► │  nodod  ── núcleo Meshtastic ──┐                          │
  app Meshtastic ─ TCP ► │                                │                          │
                         │  mcd    ── núcleo MeshCore ────┼── protocolo módem ───────┼──► módem LoRa )))
  tus apps ── JSON ────► │                                │   (USB-serie o TCP)      │    mismo firmware
  app Meshtastic ─ TCP ► │  Reticulum (planificado) ──────┘                          │    para las 3 redes
                         └───────────────────────────────────────────────────────────┘
```

## Qué demuestra
1. **Un solo firmware para varias redes.** `nodod` (Meshtastic) y `mcd` (MeshCore) usan **la misma placa con el
   mismo firmware, sin regrabar**. Sólo cambia la configuración de radio que manda el host.
2. **La misma app para todas.** Los dos servicios hablan **la misma API JSON**, con las mismas órdenes y los mismos
   eventos (los de `mcd` llevan además `"network":"meshcore"`). Una app escrita para uno funciona con el otro
   cambiando sólo el socket. `clientes/nodo_cli.py` es el ejemplo.
3. **Las apps que ya existen siguen valiendo.** Los dos servicios ofrecen además la **API de cliente de Meshtastic por
   TCP**. La app y la CLI oficiales de Meshtastic se conectan a `nodod`, **y también a `mcd`, donde ven la red
   MeshCore como si fuera Meshtastic** (nodos, canales, texto, ACK).
4. **El host da más de sí.** Sin los límites del MCU hay sitio para varias apps a la vez, historial y almacén de
   mensajes en disco, pruebas automáticas de redes enteras en el aire virtual y depuración con las herramientas de
   siempre.
5. **Los núcleos siguen siendo portables.** Están en C99, sin memoria dinámica ni hilos. El mismo código puede ir en el
   móvil o, si se quiere un aparato autónomo, en el propio ESP32 junto al módem
   ([ARQUITECTURA.md](docs/ARQUITECTURA.md)).

## Estado de cada protocolo
| Red | Servicio | Estado |
|---|---|---|
| **Meshtastic 2.8.4** | `nodod` | ✅ **Probado por radio** contra un nodo oficial: canales cifrados (AES-128/256), directos con clave pública (PKI), ACK y reintentos, retransmisión con `next_hop`, NodeInfo y posición. Apps oficiales por TCP 4403, con configuración desde la app. |
| **MeshCore 1.19** | `mcd` | 🧪 **Probado en el aire virtual** y con vectores generados aparte (libsodium): anuncios firmados con Ed25519, canal Public y `#canales`, directos con ACK y caminos aprendidos, rol repetidor. API JSON y API de Meshtastic (TCP 4404). **Falta probarlo por radio** contra un nodo MeshCore real, y la API propia de las apps de MeshCore (TCP 5000). Detalles en [MESHCORE.md](docs/MESHCORE.md). |
| **Reticulum** | — | 🔜 **Planificado** (ver la [hoja de ruta](#hoja-de-ruta)). Esta arquitectura se inspira precisamente en el RNode de Reticulum: módem sencillo y pila en el host. |

> [!IMPORTANT]
> **Una radio escucha una sola red cada vez.** Meshtastic y MeshCore usan otra frecuencia, otro ancho de banda y otra
> palabra de sincronización, así que una placa no puede oír las dos a la vez. Hoy cada servicio abre su placa en
> exclusiva: con **una placa** tienes la red que elijas; con **una placa por red**, todas a la vez en el mismo host y
> con la misma app. El firmware es el mismo en todas.

## La API en 30 segundos
`nodod` abre `$XDG_RUNTIME_DIR/nodo.sock` y `mcd` abre `$XDG_RUNTIME_DIR/meshcore.sock`. Los dos hablan **una línea
JSON por mensaje**:

```
→ {"cmd":"send_text","text":"Hola desde el puesto 4","to":"^all","req":"a1"}
← {"req":"a1","ok":true,"id":2864434397}
← {"event":"tx_result","id":2864434397,"status":"sent","airtime_ms":395}
← {"event":"text","from":"!12345678","to":"^all","rssi":-80,"snr":6.00,"text":"Recibido", ...}
```

| Órdenes | Eventos |
|---|---|
| `send_text`, `send_position`, `send_toque`, `info`, `nodes`, `status`, `history`, `outbox`, `outbox_del`, `forget`, `subscribe` | `ready`, `text`, `toque`, `nodeinfo`, `position`, `tx_result`, `ack`, `status`, `packet`, `log`, `modem_error` |

Lo que no existe en una red se contesta con un error. Por ejemplo, en MeshCore la posición va dentro del anuncio, así
que en vez de `send_position` se usa `advert`. Lo propio de cada red va en órdenes añadidas, sin cambiar las comunes.
Referencia completa en [SERVICIO.md](docs/SERVICIO.md); diferencias de `mcd` en [MESHCORE.md §7](docs/MESHCORE.md).

## Empezar
```bash
make                  # nodod, mcd y pruebas
make test             # pruebas sin hardware (los dos núcleos, cifrado, PKI, servicio)

# Meshtastic
./build/nodod -d /dev/ttyUSB0 -n "Base" -c BASE
python3 clientes/nodo_cli.py escuchar                                  # en otra terminal (o varias)
meshtastic --host 127.0.0.1 --info                                     # CLI oficial (pip install meshtastic)

# MeshCore: la misma placa (parando antes nodod) u otra
./meshcore/build/mcd -d /dev/ttyUSB0 -n "Base" -C "#pruebas"
python3 clientes/nodo_cli.py --socket $XDG_RUNTIME_DIR/meshcore.sock escuchar   # la misma app
python3 -c "import meshtastic.tcp_interface as t; t.TCPInterface('127.0.0.1', portNumber=4404).showInfo()"
                                                # la red MeshCore vista por la librería oficial de Meshtastic
```

Sin hardware, redes enteras en el aire virtual:
```bash
python3 simulador/aire.py simulador/escenarios/batida.json --lanzar   # 8 nodos Meshtastic
make test-meshcore-red                                                # 3 nodos MeshCore, uno de ellos repetidor
```

Firmware del módem (PlatformIO), **el mismo para todas las redes**:
```bash
make firmware                                                   # FW_ENV=heltec_v2_0 para la V2.0
cd firmware/modem && pio run -e heltec_v2_1 -t upload           # BORRA el firmware que tenga la placa
```

> [!TIP]
> Para usarlos como servicios de usuario de systemd, mira la primera línea de
> [`servicio/nodod.service`](servicio/nodod.service) y de [`meshcore/servicio/mcd.service`](meshcore/servicio/mcd.service).

> [!WARNING]
> La API TCP de Meshtastic no tiene contraseña (igual que la oficial). Con `-T 0.0.0.0:puerto`, cualquiera en esa red
> puede usar el nodo: ábrela sólo en redes de confianza.

## Hoja de ruta
**Reticulum.** El módem ya hace lo mismo que un RNode: radio configurable desde el host, paquetes crudos, RSSI y SNR.
El plan, por orden:
1. **Una interfaz para la pila oficial de Reticulum (`rnsd`)** que hable nuestro protocolo de módem, para que
   Reticulum, LXMF y sus apps (Sideband, NomadNet) usen la placa sin regrabarla. Reticulum manda paquetes de hasta
   500 bytes y LoRa admite 255, así que hay que partirlos en dos tramas como hace el RNode **(verificar** el formato
   exacto).
2. **El mismo puente JSON** que `nodod` y `mcd` (texto por LXMF, nodos por anuncios), para que la misma app hable
   también con Reticulum.
3. Revisar la licencia de Reticulum antes de integrar o distribuir nada suyo.

**Lo demás:**
- MeshCore: prueba por radio con un nodo real y API de las apps de MeshCore (TCP 5000).
- **Varias redes con una sola placa**, por turnos (escuchando un rato con cada configuración). Sólo tiene sentido con
  poco tráfico, porque mientras escucha una red pierde lo que llegue por la otra. Por estudiar.
- **Pasarela entre redes**: un programa pequeño conectado a los sockets JSON de dos servicios, sin cambiarlos.
- Meshtastic: telemetría, traceroute, waypoints y canales AEAD.
- Hardware: Heltec V3 (SX1262), Bluetooth LE hacia el móvil y equipos todo en uno (T-Deck).

## Estructura
| Carpeta | Qué es |
|---|---|
| `firmware/modem/` | Firmware del MÓDEM, común a todas las redes, para Heltec V2 (SX1276): radio, sub-banda, potencia, duty cycle y CAD |
| `comun/` | Protocolo módem ↔ host (tramas COBS + CRC16) y tabla de sub-bandas EU, compartido por el firmware y los núcleos |
| `nucleo/` | Núcleo Meshtastic: librería C99 portable (sin memoria dinámica ni hilos) y su API de cliente (`api_mt.c`) |
| `servicio/` | `nodod`: servicio Meshtastic (JSON por socket Unix + API de Meshtastic por TCP), almacén y unidad de systemd |
| `meshcore/` | Núcleo MeshCore (`mc.c`, con Ed25519), servicio `mcd` (misma API JSON + API de Meshtastic), pruebas y una herramienta para escuchar una red MeshCore |
| `clientes/` | `nodo_cli.py`: app de consola de ejemplo, la misma para las dos redes |
| `simulador/` | Aire virtual: módems simulados para probar redes sin radio (separa las redes por frecuencia, BW, SF y sync) |
| `tests/` | Pruebas sin hardware de la parte de Meshtastic |
| `docs/` | Arquitectura, API, protocolo del módem, MeshCore, mensajes de un toque y simulador |

Pruebas que necesitan la librería oficial de Python (`pip install meshtastic`): `make test-api`, `make test-admin`,
`make test-posicion`, `make test-almacen` y `make -C meshcore test-api`.

> [!NOTE]
> "Meshtastic" es una marca registrada de sus dueños; MeshCore y Reticulum son proyectos de sus autores. Este
> proyecto no está afiliado a ninguno de ellos: sólo es **compatible** con sus protocolos (versiones de referencia:
> Meshtastic 2.8.4 y MeshCore 1.19.0).

## Licencia
[GPL-3.0-or-later](LICENSE): el núcleo Meshtastic se basa en su protocolo y su código. MeshCore tiene licencia MIT (su
Ed25519, zlib); el Ed25519 del núcleo MeshCore deriva de TweetNaCl (dominio público).
AES de [tiny-AES-c](https://github.com/kokke/tiny-AES-c) (dominio público, `nucleo/third_party/`).
