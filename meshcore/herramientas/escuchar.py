#!/usr/bin/env python3
"""Escuchar una red MeshCore con nuestro módem (firmware/modem), sin núcleo. GPL-3.0-or-later.

Habla directamente el protocolo módem <-> host (docs/PROTOCOLO_MODEM.md): HELLO, CONFIG con los parámetros de radio de
MeshCore y, desde ahí, enseña cada paquete que se oye (RSSI, SNR, error de frecuencia) descodificado como MeshCore:
cabecera, camino, anuncios (nombre, clave, posición, firma) y mensajes del canal Public (descifrados).
Sirve para comprobar la radio y para sacar paquetes reales para las pruebas del núcleo (--registro).

    python3 meshcore/herramientas/escuchar.py /dev/ttyUSB0 --registro capturas.jsonl
    python3 meshcore/herramientas/escuchar.py tcp://127.0.0.1:4600          # módem del aire virtual
    python3 meshcore/herramientas/escuchar.py /dev/ttyUSB0 --tx 1100...      # además, transmitir un paquete crudo

Por defecto, el preset EU/UK "narrow" de MeshCore: 869,618 MHz, 62,5 kHz, SF8, CR 4/5, sincronía 0x12, preámbulo 32.
La firma de los anuncios se comprueba si está PyNaCl y los mensajes de canal se descifran si está `cryptography`;
sin ellas se enseña el resto. El puerto serie no necesita pyserial.
"""
import argparse
import base64
import hashlib
import hmac
import json
import os
import select
import socket
import struct
import sys
import termios
import time

HELLO, CONFIG, TX, STATUS_REQ, STANDBY = 0x01, 0x02, 0x03, 0x06, 0x07
INFO, CONFIG_ACK, TX_RESULT, RX, STATUS, LOG = 0x81, 0x82, 0x83, 0x85, 0x86, 0x8F
TX_ESTADO = ["enviado", "duty cycle", "demasiado largo", "sin configurar", "canal ocupado", "cancelado", "cola llena",
             "error de radio"]

TIPOS = ["REQ", "RESPONSE", "TXT_MSG", "ACK", "ADVERT", "GRP_TXT", "GRP_DATA", "ANON_REQ", "PATH", "TRACE",
         "MULTIPART", "CONTROL", "?12", "?13", "?14", "RAW_CUSTOM"]
RUTAS = ["inundación+códigos", "inundación", "directo", "directo+códigos"]
ADV_TIPOS = {0: "ninguno", 1: "chat", 2: "repetidor", 3: "sala", 4: "sensor"}
PUBLIC_PSK = base64.b64decode("izOH6cXN6mrJ5e26oRXNcg==")


# ---------------------------------------------------------------- tramas (comun/src/modem_proto.c)
def crc16(b):
    c = 0xFFFF
    for x in b:
        c ^= x << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


def cobs_enc(b):
    out, blk = bytearray(), bytearray()
    for x in b:
        if x == 0:
            out += bytes([len(blk) + 1]) + blk
            blk = bytearray()
        else:
            blk.append(x)
            if len(blk) == 254:
                out += b"\xff" + blk
                blk = bytearray()
    out += bytes([len(blk) + 1]) + blk
    return bytes(out)


def cobs_dec(b):
    out, i = bytearray(), 0
    while i < len(b):
        c = b[i]
        if c == 0 or i + c > len(b) + 1:
            return None
        out += b[i + 1:i + c]
        i += c
        if c != 0xFF and i < len(b):
            out.append(0)
    return bytes(out)


def trama(tipo, seq, carga):
    raw = bytes([tipo, seq]) + carga
    return cobs_enc(raw + struct.pack("<H", crc16(raw))) + b"\0"


class Modem:
    def __init__(self, dest):
        self.sock = self.fd = None
        if dest.startswith("tcp://"):
            host, puerto = dest[6:].rsplit(":", 1)
            self.sock = socket.create_connection((host, int(puerto)))
        else:
            self.fd = os.open(dest, os.O_RDWR | os.O_NOCTTY)
            at = termios.tcgetattr(self.fd)
            at[0] = at[1] = at[3] = 0                       # sin procesar nada
            at[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
            at[4] = at[5] = termios.B115200
            at[6][termios.VMIN], at[6][termios.VTIME] = 0, 0
            termios.tcsetattr(self.fd, termios.TCSANOW, at)
            termios.tcflush(self.fd, termios.TCIOFLUSH)
        self.buf = bytearray()
        self.seq = 0

    def fileno(self):
        return self.sock.fileno() if self.sock else self.fd

    def enviar(self, tipo, carga=b""):
        self.seq = (self.seq % 255) + 1
        t = trama(tipo, self.seq, carga)
        if self.sock:
            self.sock.sendall(t)
        else:
            os.write(self.fd, t)
        return self.seq

    def leer(self, espera):
        """Devuelve una lista de (tipo, seq, carga) de las tramas completas que lleguen en `espera` segundos."""
        out = []
        r, _, _ = select.select([self.fileno()], [], [], espera)
        if not r:
            return out
        d = self.sock.recv(4096) if self.sock else os.read(self.fd, 4096)
        if not d:
            raise EOFError("el módem ha cerrado la conexión")
        self.buf += d
        while b"\0" in self.buf:
            i = self.buf.index(0)
            raw = cobs_dec(bytes(self.buf[:i]))
            del self.buf[:i + 1]
            if not raw or len(raw) < 4 or crc16(raw[:-2]) != struct.unpack("<H", raw[-2:])[0]:
                continue
            out.append((raw[0], raw[1], raw[2:-2]))
        return out

    def esperar(self, tipo, segundos):
        fin = time.time() + segundos
        while time.time() < fin:
            for t in self.leer(0.2):
                if t[0] == tipo:
                    return t
                manejar_otra(t)
        return None


def manejar_otra(t):
    if t[0] == LOG:
        print("  [módem] %s" % t[2][1:].decode("utf-8", "replace"))


# ---------------------------------------------------------------- MeshCore (docs/packet_format.md, payloads.md)
def descifrar(secreto32, datos):
    """MAC (2) + AES-128-ECB. None si el MAC no cuadra o no está `cryptography`."""
    try:
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    except ImportError:
        return None
    if len(datos) <= 2 or (len(datos) - 2) % 16:
        return None
    mac = hmac.new(secreto32, datos[2:], hashlib.sha256).digest()[:2]
    if mac != datos[:2]:
        return None
    d = Cipher(algorithms.AES(secreto32[:16]), modes.ECB()).decryptor()
    return d.update(datos[2:]) + d.finalize()


def verificar_firma(pub, firma, msg):
    try:
        import nacl.signing
        import nacl.exceptions
    except ImportError:
        return None
    try:
        nacl.signing.VerifyKey(pub).verify(msg, firma)
        return True
    except nacl.exceptions.BadSignatureError:
        return False


def descodificar(p):
    """Diccionario con lo que se entiende del paquete (para enseñar y para el registro)."""
    r = {}
    if len(p) < 2:
        return {"error": "corto"}
    h = p[0]
    ruta, tipo, ver = h & 3, (h >> 2) & 15, h >> 6
    r.update(ruta=RUTAS[ruta], tipo=TIPOS[tipo], ver=ver + 1)
    i = 1
    if ruta in (0, 3):
        if len(p) < 6:
            return dict(r, error="corto")
        r["codigos"] = list(struct.unpack("<HH", p[1:5]))
        i = 5
    pl = p[i]
    i += 1
    tam, saltos = (pl >> 6) + 1, pl & 63
    camino = p[i:i + tam * saltos]
    i += tam * saltos
    r.update(saltos=saltos, hash_bytes=tam, camino=camino.hex())
    c = p[i:]
    r["carga"] = len(c)
    if tipo == 4 and len(c) >= 100:   # ADVERT
        pub, ts, firma, datos = c[:32], struct.unpack("<I", c[32:36])[0], c[36:100], c[100:]
        r.update(clave=pub.hex(), hora=ts, hora_txt=time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(ts)))
        ok = verificar_firma(pub, firma, pub + c[32:36] + datos[:32])
        if ok is not None:
            r["firma_ok"] = ok
        if datos:
            fl = datos[0]
            r["nodo"] = ADV_TIPOS.get(fl & 15, str(fl & 15))
            j = 1
            if fl & 0x10:
                la, lo = struct.unpack("<ii", datos[j:j + 8])
                r.update(lat=la / 1e6, lon=lo / 1e6)
                j += 8
            if fl & 0x20:
                j += 2
            if fl & 0x40:
                j += 2
            if fl & 0x80:
                r["nombre"] = datos[j:].decode("utf-8", "replace")
    elif tipo in (5, 6) and len(c) > 3:   # GRP_TXT / GRP_DATA
        r["canal_hash"] = "%02x" % c[0]
        if c[0] == hashlib.sha256(PUBLIC_PSK).digest()[0]:
            d = descifrar(PUBLIC_PSK + bytes(16), c[1:])
            if d is not None:
                r["canal"] = "Public"
                r["hora"] = struct.unpack("<I", d[:4])[0]
                if tipo == 5:
                    r["texto"] = d[5:].rstrip(b"\0").decode("utf-8", "replace")
                else:
                    r.update(dato_tipo="%04x" % struct.unpack("<H", d[:2])[0], dato=d[3:3 + d[2]].hex())
    elif tipo in (0, 1, 2, 8) and len(c) > 4:
        r.update(destino="%02x" % c[0], origen="%02x" % c[1])
    elif tipo == 3 and len(c) >= 4:
        r["ack"] = c[:4].hex()
    elif tipo == 7 and len(c) > 35:
        r.update(destino="%02x" % c[0], clave_origen=c[1:33].hex())
    return r


def resumen(d):
    s = "%s %s" % (d.get("tipo"), d.get("ruta"))
    if d.get("saltos"):
        s += " %d saltos [%s]" % (d["saltos"], d["camino"])
    for k in ("nombre", "nodo", "texto", "canal", "destino", "origen", "ack", "canal_hash"):
        if k in d:
            s += " %s=%r" % (k, d[k])
    if "lat" in d:
        s += " pos=%.5f,%.5f" % (d["lat"], d["lon"])
    if "firma_ok" in d:
        s += " firma=%s" % ("bien" if d["firma_ok"] else "MAL")
    if "clave" in d:
        s += " clave=%s…" % d["clave"][:12]
    return s


# ---------------------------------------------------------------- principal
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("modem", help="/dev/ttyUSB0 o tcp://host:puerto")
    ap.add_argument("--freq", type=float, default=869.618, help="MHz")
    ap.add_argument("--bw", type=float, default=62.5, help="kHz")
    ap.add_argument("--sf", type=int, default=8)
    ap.add_argument("--cr", type=int, default=5, help="5..8 (4/5..4/8); al recibir da igual: va en la cabecera LoRa")
    ap.add_argument("--sync", type=lambda x: int(x, 0), default=0x12)
    ap.add_argument("--preambulo", type=int, default=None, help="por defecto 32 con SF<=8 y 16 con SF>=9, como MeshCore")
    ap.add_argument("--potencia", type=int, default=14, help="dBm pedidos (el módem los recorta al límite legal)")
    ap.add_argument("--tx", action="append", default=[], help="paquete crudo en hexadecimal para transmitir al empezar")
    ap.add_argument("--registro", help="añadir cada paquete oído a este fichero (JSON lines)")
    ap.add_argument("--duracion", type=float, help="segundos; sin esto, hasta Ctrl-C")
    a = ap.parse_args()
    pre = a.preambulo or (32 if a.sf <= 8 else 16)

    m = Modem(a.modem)
    m.enviar(HELLO, bytes([1]))
    info = m.esperar(INFO, 5)
    if not info:
        sys.exit("el módem no contesta a HELLO (¿firmware del módem? ¿otro programa usa el puerto?)")
    p = info[2]
    print("módem: versión %d, placa %d, chip %d, mac %s, fw %d, %s" % (
        p[0], p[1], p[2], p[3:9].hex(":"), struct.unpack("<H", p[10:12])[0], p[12:].decode("utf-8", "replace")))
    cfg = struct.pack("<IIBBBHb", int(round(a.freq * 1e6)), int(round(a.bw * 1e3)), a.sf, a.cr, a.sync, pre, a.potencia)
    m.enviar(CONFIG, cfg)
    ack = m.esperar(CONFIG_ACK, 5)
    if not ack or ack[2][0] != 0:
        sys.exit("el módem rechaza la configuración (%s)" % ({1: "fuera de banda", 2: "parámetros"}.get(
            ack[2][0], "?") if ack else "sin respuesta"))
    st, pw, ranura, duty, lim = struct.unpack("<BbHHI", ack[2][:10])
    print("radio: %.3f MHz, %.1f kHz, SF%d, CR 4/%d, sincronía 0x%02x, preámbulo %d, %d dBm aplicados, "
          "ranura %d ms, duty %d ‰ (%d ms/h)" % (a.freq, a.bw, a.sf, a.cr, a.sync, pre, pw, ranura, duty, lim))

    tx_id = 0
    for h in a.tx:
        tx_id += 1
        m.enviar(TX, struct.pack("<HHH", tx_id, 0, 0) + bytes.fromhex(h))
    reg = open(a.registro, "a") if a.registro else None
    fin = time.time() + a.duracion if a.duracion else None
    n = 0
    print("escuchando… (Ctrl-C para acabar)", flush=True)
    try:
        while fin is None or time.time() < fin:
            for tipo, seq, c in m.leer(0.5):
                if tipo == RX and len(c) >= 12:
                    rssi, snr4, ferr, ms = struct.unpack("<hhiI", c[:12])
                    pkt = c[12:]
                    d = descodificar(pkt)
                    n += 1
                    print("%s RX %3d B rssi %4d snr %5.2f ferr %+6d Hz  %s" % (
                        time.strftime("%H:%M:%S"), len(pkt), rssi, snr4 / 4, ferr, resumen(d)), flush=True)
                    if reg:
                        reg.write(json.dumps(dict(t=time.time(), rssi=rssi, snr=snr4 / 4, ferr=ferr, hex=pkt.hex(),
                                                  **d), ensure_ascii=False) + "\n")
                        reg.flush()
                elif tipo == TX_RESULT:
                    i, e, toa = struct.unpack("<HBH", c[:5])
                    print("%s TX %d: %s, %d ms en el aire" % (time.strftime("%H:%M:%S"), i,
                                                             TX_ESTADO[e] if e < len(TX_ESTADO) else e, toa))
                else:
                    manejar_otra((tipo, seq, c))
    except KeyboardInterrupt:
        pass
    finally:
        try:
            m.enviar(STANDBY)
        except OSError:
            pass
    print("%d paquetes oídos" % n)


if __name__ == "__main__":
    main()
