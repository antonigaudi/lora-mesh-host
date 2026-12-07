<div align="center">

# lora-mesh-host

**Proof of concept: one LoRa modem firmware, with the protocols on the host.<br>
Meshtastic, MeshCore and (soon) Reticulum from the same app.**

[🇪🇸 Español](README.md) · 🇬🇧 English

![License: GPL-3.0](https://img.shields.io/badge/license-GPL--3.0--or--later-blue?style=for-the-badge)
![C99](https://img.shields.io/badge/cores-portable_C99-555?style=for-the-badge)
![Status: PoC](https://img.shields.io/badge/status-proof_of_concept-yellow?style=for-the-badge)

![Meshtastic 2.8.4](https://img.shields.io/badge/Meshtastic_2.8.4-tested_over_the_air-67EA94?style=flat-square)
![MeshCore 1.19](https://img.shields.io/badge/MeshCore_1.19-tested_in_simulator-2D9CDB?style=flat-square)
![Reticulum](https://img.shields.io/badge/Reticulum-planned-lightgrey?style=flat-square)
![Heltec V2](https://img.shields.io/badge/modem-Heltec_V2_(SX1276)-orange?style=flat-square)

[Architecture](docs/ARQUITECTURA.md) · [Service API](docs/SERVICIO.md) · [Modem protocol](docs/PROTOCOLO_MODEM.md) · [MeshCore](docs/MESHCORE.md) · [One-touch messages](docs/TOQUES.md) · [Simulator](docs/SIMULADOR.md)

*The detailed documents in `docs/` are in Spanish.*

</div>

## The idea
Today every LoRa mesh network ships **its own firmware**. Meshtastic, MeshCore and Reticulum's RNode all do the same
thing with the radio, but each one puts its protocol, encryption, routing, node list and phone API inside the
microcontroller. Switching networks means **reflashing the board**, every improvement is another firmware update, and
everything has to fit in an MCU's RAM and flash.

This project tests **a different split of the work**:

| | Traditional firmware | lora-mesh-host |
|---|---|---|
| What the board does | Everything: radio, protocol, encryption, routing, nodes, app API | **Only the radio**: send, receive, listen before talk and enforce the regulations |
| Where the protocol lives | On the MCU, one firmware per network | On the **host** (PC, Raspberry Pi and, later, the phone), one C core per network |
| Switching networks | Reflash | **Start another service** with the same board |
| Apps | One app per network | **The same API** for every network |
| Limits | MCU RAM and flash | The host's |
| Testing a whole mesh | Several boards | **Virtual air**, no hardware |

The modem firmware is **about 400 lines** (plus about 280 for the modem ↔ host protocol, shared with the host) and
**knows nothing about any network**. The host sends it the frequency, bandwidth, SF, sync word and preamble, then
hands it raw packets. What the board does enforce, whoever is connected, is **the regulations** (EU868 sub-band,
maximum power and duty cycle), so a bug on the host cannot take it outside the law.

> [!NOTE]
> **Inspired by Reticulum's RNode.** The idea is not new: it is the structure of the
> [RNode](https://unsigned.io/rnode/) from [Reticulum](https://reticulum.network/), by Mark Qvist. In the RNode, the
> board is a LoRa modem configured by the host (frequency, bandwidth, SF, power) that only passes packets, and the
> whole network stack runs on the computer. This project brings that same split to Meshtastic and MeshCore, which
> today put everything in the firmware. What differs from the RNode: our own modem ↔ host protocol (COBS + CRC16
> frames instead of KISS), and a modem that also enforces the EU868 regulations and applies the contention window the
> host asks for (listen before talk with fixed and random slots), because Meshtastic and MeshCore need it. It uses no
> code from Reticulum or the RNode.

```
                         ┌─────────────── HOST (Linux / Raspberry Pi) ───────────────┐
  your apps ── JSON ───► │  nodod  ── Meshtastic core ────┐                          │
  Meshtastic app ─ TCP ► │                                │                          │
                         │  mcd    ── MeshCore core ──────┼── modem protocol ────────┼──► LoRa modem )))
  your apps ── JSON ───► │                                │   (USB serial or TCP)    │    same firmware
  Meshtastic app ─ TCP ► │  Reticulum (planned) ──────────┘                          │    for all 3 networks
                         └───────────────────────────────────────────────────────────┘
```

## What it shows
1. **One firmware for several networks.** `nodod` (Meshtastic) and `mcd` (MeshCore) use **the same board with the
   same firmware, no reflashing**. Only the radio configuration sent by the host changes.
2. **The same app for all of them.** Both services speak **the same JSON API**, with the same commands and the same
   events (`mcd`'s also carry `"network":"meshcore"`). An app written for one works with the other by changing only
   the socket. `clientes/nodo_cli.py` is the example.
3. **Existing apps still work.** Both services also offer the **Meshtastic client API over TCP**. The official
   Meshtastic app and CLI connect to `nodod`, **and also to `mcd`, where they see the MeshCore mesh as if it were
   Meshtastic** (nodes, channels, text, ACKs).
4. **The host has room to spare.** Free of MCU limits, there is room for several apps at once, on-disk history and
   message store, automated tests of whole meshes in the virtual air, and debugging with everyday tools.
5. **The cores stay portable.** They are C99, with no dynamic memory and no threads. The same code can run on a phone
   or, for a standalone device, on the ESP32 itself next to the modem ([ARQUITECTURA.md](docs/ARQUITECTURA.md)).

## Status of each protocol
| Network | Service | Status |
|---|---|---|
| **Meshtastic 2.8.4** | `nodod` | ✅ **Tested over the air** against an official node: encrypted channels (AES-128/256), public-key direct messages (PKI), ACKs and retries, rebroadcast with `next_hop`, NodeInfo and position. Official apps over TCP 4403, with configuration from the app. |
| **MeshCore 1.19** | `mcd` | 🧪 **Tested in the virtual air** and with vectors generated independently (libsodium): Ed25519-signed adverts, Public channel and `#channels`, direct messages with ACKs and learned paths, repeater role. JSON API and Meshtastic API (TCP 4404). **Not yet tested over the air** against a real MeshCore node; the MeshCore apps' own API (TCP 5000) is still missing. Details in [MESHCORE.md](docs/MESHCORE.md). |
| **Reticulum** | — | 🔜 **Planned** (see the [roadmap](#roadmap)). This architecture is directly inspired by Reticulum's RNode: a simple modem and the stack on the host. |

> [!IMPORTANT]
> **One radio listens to one network at a time.** Meshtastic and MeshCore use a different frequency, bandwidth and
> sync word, so one board cannot hear both at once. Today each service opens its board exclusively: with **one board**
> you get the network you choose; with **one board per network**, all of them at once on the same host and with the
> same app. The firmware is the same on all of them.

## The API in 30 seconds
`nodod` opens `$XDG_RUNTIME_DIR/nodo.sock` and `mcd` opens `$XDG_RUNTIME_DIR/meshcore.sock`. Both speak **one JSON line
per message**:

```
→ {"cmd":"send_text","text":"Hello from post 4","to":"^all","req":"a1"}
← {"req":"a1","ok":true,"id":2864434397}
← {"event":"tx_result","id":2864434397,"status":"sent","airtime_ms":395}
← {"event":"text","from":"!12345678","to":"^all","rssi":-80,"snr":6.00,"text":"Received", ...}
```

| Commands | Events |
|---|---|
| `send_text`, `send_position`, `send_toque`, `info`, `nodes`, `status`, `history`, `outbox`, `outbox_del`, `forget`, `subscribe` | `ready`, `text`, `toque`, `nodeinfo`, `position`, `tx_result`, `ack`, `status`, `packet`, `log`, `modem_error` |

Anything a network does not have is answered with an error. For example, in MeshCore the position travels inside the
advert, so `advert` is used instead of `send_position`. Network-specific features are added as new commands, without
changing the common ones. Full reference in [SERVICIO.md](docs/SERVICIO.md); `mcd`'s differences in
[MESHCORE.md §7](docs/MESHCORE.md).

## Getting started
```bash
make                  # nodod, mcd and tests
make test             # hardware-free tests (both cores, crypto, PKI, service)

# Meshtastic
./build/nodod -d /dev/ttyUSB0 -n "Base" -c BASE
python3 clientes/nodo_cli.py escuchar                                  # in another terminal (or several)
meshtastic --host 127.0.0.1 --info                                     # official CLI (pip install meshtastic)

# MeshCore: the same board (stop nodod first) or another one
./meshcore/build/mcd -d /dev/ttyUSB0 -n "Base" -C "#test"
python3 clientes/nodo_cli.py --socket $XDG_RUNTIME_DIR/meshcore.sock escuchar   # the same app
python3 -c "import meshtastic.tcp_interface as t; t.TCPInterface('127.0.0.1', portNumber=4404).showInfo()"
                                                # the MeshCore mesh seen by the official Meshtastic library
```

Without hardware, whole meshes in the virtual air:
```bash
python3 simulador/aire.py simulador/escenarios/batida.json --lanzar   # 8 Meshtastic nodes
make test-meshcore-red                                                # 3 MeshCore nodes, one a repeater
```

Modem firmware (PlatformIO), **the same for every network**:
```bash
make firmware                                                   # FW_ENV=heltec_v2_0 for the V2.0
cd firmware/modem && pio run -e heltec_v2_1 -t upload           # ERASES whatever firmware the board has
```

> [!TIP]
> To run them as systemd user services, see the first line of [`servicio/nodod.service`](servicio/nodod.service) and
> of [`meshcore/servicio/mcd.service`](meshcore/servicio/mcd.service).

> [!WARNING]
> The Meshtastic TCP API has no password (just like the official one). With `-T 0.0.0.0:port`, anyone on that network
> can use the node: only open it on trusted networks.

## Roadmap
**Reticulum.** The modem already does what an RNode does: radio configured by the host, raw packets, RSSI and SNR.
The plan, in order:
1. **An interface for the official Reticulum stack (`rnsd`)** that speaks our modem protocol, so Reticulum, LXMF and
   their apps (Sideband, NomadNet) can use the board without reflashing it. Reticulum sends packets of up to 500 bytes
   and LoRa carries 255, so they must be split into two frames as the RNode does **(to be verified:** the exact
   format).
2. **The same JSON bridge** as `nodod` and `mcd` (text over LXMF, nodes from announces), so the same app also talks to
   Reticulum.
3. Review Reticulum's license before integrating or distributing any of its code.

**Everything else:**
- MeshCore: over-the-air test against a real node, and the MeshCore apps' API (TCP 5000).
- **Several networks with a single board**, taking turns (listening for a while with each configuration). Only makes
  sense with light traffic, since while it listens to one network it misses whatever arrives on the other. To be
  studied.
- **Gateway between networks**: a small program connected to the JSON sockets of two services, without changing them.
- Meshtastic: telemetry, traceroute, waypoints and AEAD channels.
- Hardware: Heltec V3 (SX1262), Bluetooth LE to the phone and all-in-one devices (T-Deck).

## Layout
| Folder | What it is |
|---|---|
| `firmware/modem/` | MODEM firmware, shared by every network, for Heltec V2 (SX1276): radio, sub-band, power, duty cycle and CAD |
| `comun/` | Modem ↔ host protocol (COBS + CRC16 frames) and EU sub-band table, shared by the firmware and the cores |
| `nucleo/` | Meshtastic core: portable C99 library (no dynamic memory, no threads) and its client API (`api_mt.c`) |
| `servicio/` | `nodod`: Meshtastic service (JSON over a Unix socket + Meshtastic API over TCP), message store and systemd unit |
| `meshcore/` | MeshCore core (`mc.c`, with Ed25519), `mcd` service (same JSON API + Meshtastic API), tests and a tool to listen to a MeshCore mesh |
| `clientes/` | `nodo_cli.py`: example console app, the same for both networks |
| `simulador/` | Virtual air: simulated modems to test meshes without a radio (keeps networks apart by frequency, BW, SF and sync) |
| `tests/` | Hardware-free tests for the Meshtastic side |
| `docs/` | Architecture, API, modem protocol, MeshCore, one-touch messages and simulator |

Tests that need the official Python library (`pip install meshtastic`): `make test-api`, `make test-admin`,
`make test-posicion`, `make test-almacen` and `make -C meshcore test-api`.

> [!NOTE]
> "Meshtastic" is a registered trademark of its owners; MeshCore and Reticulum are projects of their respective
> authors. This project is not affiliated with any of them: it is only **compatible** with their protocols (reference
> versions: Meshtastic 2.8.4 and MeshCore 1.19.0).

## License
[GPL-3.0-or-later](LICENSE): the Meshtastic core is based on its protocol and code. MeshCore is MIT-licensed (its
Ed25519, zlib); the MeshCore core's Ed25519 is derived from TweetNaCl (public domain).
AES from [tiny-AES-c](https://github.com/kokke/tiny-AES-c) (public domain, `nucleo/third_party/`).
