#!/usr/bin/env python3
"""Prueba del servicio sin hardware: un módem falso en un pseudo-terminal, nodod de verdad y DOS apps a la vez.
    python3 -I tests/test_servicio.py      (desde la raíz del repo, después de make)
GPL-3.0-or-later."""
import json
import os
import pty
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import tty

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

AQUI = os.path.dirname(os.path.abspath(__file__))
NODOD = os.path.join(AQUI, "..", "build", "nodod")
KEY = bytes.fromhex("d4f1bb3a20290759f0bcffabcf4e6901")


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
        out += b[i + 1:i + c]
        i += c
        if c != 0xFF and i < len(b):
            out.append(0)
    return bytes(out)


def trama(tipo, seq, carga):
    raw = bytes([tipo, seq]) + carga
    return cobs_enc(raw + struct.pack("<H", crc16(raw))) + b"\0"


def cifrar(frm, pid, datos):
    nonce = struct.pack("<QI", pid, frm) + b"\0" * 4
    return Cipher(algorithms.AES(KEY), modes.CTR(nonce)).encryptor().update(datos)


class ModemFalso(threading.Thread):
    def __init__(self, fd):
        super().__init__(daemon=True)
        self.fd, self.tx = fd, []
        self.parado = False

    def enviar(self, tipo, seq, carga):
        os.write(self.fd, trama(tipo, seq, carga))

    def run(self):
        buf = b""
        while not self.parado:
            try:
                d = os.read(self.fd, 1024)
            except OSError:
                return
            buf += d
            while b"\0" in buf:
                f, buf = buf.split(b"\0", 1)
                raw = cobs_dec(f)
                if len(raw) < 4 or struct.unpack("<H", raw[-2:])[0] != crc16(raw[:-2]):
                    continue
                t, seq, p = raw[0], raw[1], raw[2:-2]
                if t == 0x01:      # HELLO -> INFO
                    self.enviar(0x81, seq, bytes([1, 2, 1, 0x24, 0x0a, 0xc4, 0xaa, 0xbb, 0xcc, 20, 1, 0]) + b"falso")
                elif t == 0x02:    # CONFIG -> ACK
                    self.enviar(0x82, seq, bytes([0, 20]) + struct.pack("<HHI", 26, 100, 360000))
                elif t == 0x03:    # TX -> enviado
                    tid = struct.unpack("<H", p[:2])[0]
                    self.tx.append(p[6:])
                    self.enviar(0x83, seq, struct.pack("<HBH", tid, 0, 300))
                elif t == 0x06:
                    self.enviar(0x86, seq, struct.pack("<IIIIIIBH", 5, 300, 360000, 1, 0, 1, 0, 0))

    def recibir_texto(self, frm, pid, texto):
        datos = bytes([0x08, 0x01, 0x12, len(texto)]) + texto
        hdr = struct.pack("<IIIBBBB", 0xFFFFFFFF, frm, pid, 3 | (3 << 5), 0x08, 0, frm & 0xFF)
        meta = struct.pack("<hhiI", -80, 24, 0, 1234)
        self.enviar(0x85, 0, meta + hdr + cifrar(frm, pid, datos))


def app(ruta):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    for _ in range(50):
        try:
            s.connect(ruta)
            break
        except OSError:
            time.sleep(0.1)
    s.settimeout(5)
    return s, s.makefile("r", encoding="utf-8")


def esperar(f, cond, desc):
    t0 = time.time()
    while time.time() - t0 < 5:
        m = json.loads(f.readline())
        if cond(m):
            return m
    raise AssertionError("no llegó: " + desc)


def main():
    master, slave = pty.openpty()
    tty.setraw(master)
    modem = ModemFalso(master)
    modem.start()
    tmp = tempfile.mkdtemp()
    ruta = os.path.join(tmp, "nodo.sock")
    # -K: clave propia de la prueba; sin él nodod usaría (o crearía) la del usuario en ~/.local/state/nodo
    proc = subprocess.Popen([NODOD, "-d", os.ttyname(slave), "-s", ruta, "-n", "Prueba", "-c", "PRB", "-T", "off",
                             "-K", os.path.join(tmp, "clave")],
                            stderr=subprocess.PIPE, text=True)
    fallos = 0
    try:
        a1, f1 = app(ruta)
        a2, f2 = app(ruta)
        # las dos apps preguntan a la vez: cada una recibe SU respuesta
        a1.sendall(b'{"cmd":"info","req":"uno"}\n')
        a2.sendall(b'{"cmd":"info","req":"dos"}\n')
        r1 = esperar(f1, lambda m: "req" in m, "respuesta app 1")
        r2 = esperar(f2, lambda m: "req" in m, "respuesta app 2")
        assert r1["req"] == "uno" and r2["req"] == "dos", (r1, r2)
        # espera a que esté listo
        t0 = time.time()
        while time.time() - t0 < 5:
            a1.sendall(b'{"cmd":"info","req":"x"}\n')
            r = esperar(f1, lambda m: m.get("req") == "x", "info")
            if r["ready"]:
                break
            time.sleep(0.2)
        assert r["ready"] and r["node"] == "!c4aabbcc" and r["freq_hz"] == 869525000, r
        # llega un texto: lo ven las dos apps
        modem.recibir_texto(0x12345678, 0xCAFEBABE, "¿me oís?".encode())
        e1 = esperar(f1, lambda m: m.get("event") == "text", "texto en app 1")
        e2 = esperar(f2, lambda m: m.get("event") == "text", "texto en app 2")
        assert e1["text"] == e2["text"] == "¿me oís?" and e1["from"] == "!12345678", e1
        # la app 2 envía; la respuesta es sólo para ella y el resultado llega por evento
        a2.sendall('{"cmd":"send_text","text":"aquí \\"base\\"","req":"env"}\n'.encode())
        r = esperar(f2, lambda m: m.get("req") == "env", "respuesta envío")
        assert r["ok"], r
        e = esperar(f2, lambda m: m.get("event") == "tx_result" and m["id"] == r["id"], "tx_result")
        assert e["status"] == "sent", e
        # comprobar lo que salió por la radio: cabecera + texto descifrable
        pkt = next(p for p in modem.tx if struct.unpack("<I", p[8:12])[0] == r["id"])
        frm, pid = struct.unpack("<II", pkt[4:12])
        claro = cifrar(frm, pid, pkt[16:])
        assert claro[0:2] == b"\x08\x01" and claro[4:].decode() == 'aquí "base"', claro
        print("OK: 2 apps a la vez, recepción, envío y cifrado comprobados")
        # entradas mal formadas: se rechazan sin leer fuera de la orden ni pasar números imposibles a entero
        malas = [
            ('{"cmd":"send_text","text":"\\u1', "u corto"),             # \u con menos de 4 cifras al final
            ('{"cmd":"send_text","text":"a\\u00zz","req":"u2"}', "u2"),
            ('{"cmd":"send_text","text":"x\\u0000y","req":"u0"}', "u0"),  # NUL en mitad del texto
            ('{"cmd":"send_text","text":"x","channel":-1,"req":"c1"}', "c1"),
            ('{"cmd":"send_text","text":"x","channel":1e300,"req":"c2"}', "c2"),
            ('{"cmd":"send_text","text":"x","to":-5,"req":"t1"}', "t1"),
            ('{"cmd":"send_toque","codigo":1,"puesto":-3,"req":"q1"}', "q1"),
            ('{"cmd":"send_toque","codigo":8,"lat":9999,"lon":0,"req":"q2"}', "q2"),
            ('{"cmd":"send_position","lat":45,"lon":1e40,"req":"p1"}', "p1"),
            ('{"cmd":"history","limit":-1e20,"req":"h1"}', "h1"),
        ]
        n_tx = len(modem.tx)
        for orden, req in malas:
            a2.sendall((orden + "\n").encode())
            if req == "u corto":
                continue
            r = esperar(f2, lambda m, q=req: m.get("req") == q, "respuesta " + req)
            if req != "h1":
                assert not r["ok"], (req, r)
        time.sleep(0.5)
        assert len(modem.tx) == n_tx, "salió algo por radio con una orden mal formada"
        print("OK: órdenes mal formadas rechazadas")
    except Exception as ex:
        fallos = 1
        print("FALLO:", ex)
    finally:
        proc.terminate()
        _, err = proc.communicate(timeout=5)
        modem.parado = True
        if fallos:
            print(err)
    sys.exit(fallos)


if __name__ == "__main__":
    main()
