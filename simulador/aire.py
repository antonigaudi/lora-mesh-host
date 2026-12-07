#!/usr/bin/env python3
"""Aire virtual: simula la radio LoRa de varios nodos para probar la red sin hardware. GPL-3.0-or-later.

Cada nodo del escenario es un MÓDEM VIRTUAL que escucha en TCP (127.0.0.1, puerto base + n) y habla el mismo
protocolo que el firmware (docs/PROTOCOLO_MODEM.md). A cada uno se le conecta un `nodod -d tcp://127.0.0.1:puerto`,
que no sabe que no hay radio. El aire decide quién oye a quién:

  - pérdida por distancia (log-distancia) + sombra aleatoria + pérdidas extra por enlace,
  - ruido según el ancho de banda y SNR mínima de cada SF: por debajo, el paquete no llega,
  - tiempo en el aire real, semidúplex (quien transmite no oye) y colisiones con efecto captura,
  - CAD antes de transmitir, ventana de contienda, sub-banda, potencia y duty cycle igual que el firmware.

Sólo se oyen nodos con la misma frecuencia, BW, SF y palabra de sincronía (otros SF no interfieren: simplificación).
El tiempo es real (los servicios usan su reloj), así que una prueba con LongFast tarda lo que tardaría de verdad.

    python3 simulador/aire.py simulador/escenarios/linea.json --lanzar
    python3 clientes/nodo_cli.py escuchar --socket /tmp/.../c.sock

Con --lanzar arranca un nodod por nodo (sockets y registros en --dir) y escribe cómo conectarse a cada uno.
Sin --lanzar sólo abre los puertos y los nodod se arrancan a mano.
"""
import argparse
import asyncio
import json
import math
import os
import random
import re
import signal
import struct
import subprocess
import sys
import tempfile
import time

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.join(AQUI, "..")

# ---------------------------------------------------------------- protocolo módem (comun/src/modem_proto.h)
HELLO, CONFIG, TX, TX_CANCEL, STATUS_REQ, STANDBY = 0x01, 0x02, 0x03, 0x04, 0x06, 0x07
INFO, CONFIG_ACK, TX_RESULT, RX, STATUS, LOG = 0x81, 0x82, 0x83, 0x85, 0x86, 0x8F
SENT, DUTY, TOO_LONG, NOT_CONFIGURED, BUSY, CANCELLED, QUEUE_FULL = 0, 1, 2, 3, 4, 5, 6
TXQ, MAX_LORA, BUSY_GIVEUP_S = 8, 255, 30.0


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


def leer_bandas():
    """La tabla de sub-bandas sale de comun/src/banda_eu.h: la misma que usa el firmware."""
    txt = open(os.path.join(RAIZ, "comun", "src", "banda_eu.h"), encoding="utf-8").read()
    return [tuple(int(v) for v in m) for m in re.findall(r"\{(\d+),\s*(\d+),\s*(\d+),\s*(-?\d+)\}", txt)]


BANDAS = leer_bandas()


def buscar_banda(freq, bw):
    lo, hi = freq - bw // 2, freq + bw // 2
    for b in BANDAS:
        if lo >= b[0] and hi <= b[1]:
            return b
    return None


def tiempo_aire_ms(sf, bw, cr, pre, n):
    """Semtech AN1200.13, igual que nucleo_time_on_air_ms; el firmware redondea hacia arriba."""
    tsym = (1 << sf) / bw
    ldo = tsym > 16e-3
    bloques = max(math.ceil((8 * n - 4 * sf + 28 + 16) / (4 * (sf - 2 * ldo))), 0)
    return math.ceil(((pre + 4.25) + 8 + bloques * cr) * tsym * 1000)


SNR_MIN = {6: -5.0, 7: -7.5, 8: -10.0, 9: -12.5, 10: -15.0, 11: -17.5, 12: -20.0}   # demodulación, Semtech


# ---------------------------------------------------------------- modelo de propagación
class Modelo:
    def __init__(self, d):
        self.exp = d.get("exponente", 3.3)          # 2 = espacio libre; 2,7-3,5 campo / monte a ras de suelo
        self.sombra = d.get("sombra_db", 0.0)       # desviación de la variación aleatoria por paquete
        self.nf = d.get("figura_ruido_db", 6.0)
        self.captura = d.get("captura_db", 6.0)     # cuánto más fuerte tiene que ser un paquete para sobrevivir
        self.gant = d.get("ganancia_antena_dbi", 3.0)   # la misma ANT_GAIN_DBI que el firmware

    def perdida(self, d_m, freq, extra):
        pl1 = 20 * math.log10(freq / 1e6) - 27.55   # espacio libre a 1 m
        return pl1 + 10 * self.exp * math.log10(max(d_m, 1.0)) + extra + (random.gauss(0, self.sombra) if self.sombra else 0)

    def ruido(self, bw):
        return -174 + 10 * math.log10(bw) + self.nf


class Transmision:
    def __init__(self, nodo, pkt, inicio, fin, clave):
        self.nodo, self.pkt, self.inicio, self.fin, self.clave = nodo, pkt, inicio, fin, clave
        self.rssi = {}          # receptor -> dBm (se fija al empezar, para que colisiones y CAD sean coherentes)


def cabecera(pkt):
    if len(pkt) < 16:
        return "?"
    to, frm, pid = struct.unpack("<III", pkt[:12])
    hl, hs = pkt[12] & 7, pkt[12] >> 5
    dest = "todos" if to == 0xFFFFFFFF else "!%08x" % to
    return "!%08x→%s id %08x salto %d/%d relay %02x" % (frm, dest, pid, hs - hl, hs, pkt[15])


class Aire:
    def __init__(self, esc, puerto_base, registro):
        self.t0 = time.monotonic()
        self.modelo = Modelo(esc.get("modelo", {}))
        self.nodos = []
        self.tx = []            # transmisiones activas y recientes
        self.registro = registro
        self.stats = {"tx": 0, "rx": 0, "colision": 0, "semiduplex": 0, "debil": 0, "ocupado": 0}
        ref = None
        for i, d in enumerate(esc["nodos"]):
            if "lat" in d:      # coordenadas reales -> metros alrededor del primero
                if ref is None:
                    ref = (d["lat"], d["lon"])
                x = (d["lon"] - ref[1]) * 111320 * math.cos(math.radians(ref[0]))
                y = (d["lat"] - ref[0]) * 110540
            else:
                x, y = d.get("x", 0.0), d.get("y", 0.0)
            num = int(d["num"].lstrip("!"), 16) if "num" in d else 0xA1000001 + i
            self.nodos.append(Nodo(self, d["nombre"], num, x, y, puerto_base + i, d))
        self.extra = {}
        for e in esc.get("enlaces", []):
            v = math.inf if e.get("cortado") else e.get("extra_db", 0.0)
            self.extra[frozenset((e["a"], e["b"]))] = v

    def ahora(self):
        return time.monotonic() - self.t0

    def log(self, txt, **datos):
        print("%8.3f  %s" % (self.ahora(), txt), flush=True)
        if self.registro:
            datos.update(t=round(self.ahora(), 3), txt=txt)
            self.registro.write(json.dumps(datos, ensure_ascii=False) + "\n")
            self.registro.flush()

    def oyentes(self, tx):
        """RSSI en cada nodo que escucha el mismo canal, calculado al empezar la transmisión."""
        a = tx.nodo
        for b in self.nodos:
            if b is a or b.clave() != tx.clave:
                continue
            extra = self.extra.get(frozenset((a.nombre, b.nombre)), 0.0)
            if extra == math.inf:
                continue
            d = math.hypot(a.x - b.x, a.y - b.y)
            pl = self.modelo.perdida(d, a.cfg["freq"], extra)
            tx.rssi[b] = a.potencia + 2 * self.modelo.gant - pl

    def audible(self, rssi, nodo):
        c = nodo.cfg
        return rssi - self.modelo.ruido(c["bw"]) >= SNR_MIN.get(c["sf"], -20)

    def canal_ocupado(self, nodo):
        """CAD: ¿hay una transmisión en curso que este nodo detectaría?"""
        t = self.ahora()
        return any(x.inicio <= t < x.fin and nodo in x.rssi and self.audible(x.rssi[nodo], nodo) for x in self.tx)

    def fin_transmision(self, tx):
        tx.nodo.fin_tx(tx)
        ruido = None
        for r, rssi in tx.rssi.items():
            if r.clave() != tx.clave:
                continue
            ruido = self.modelo.ruido(r.cfg["bw"])
            snr = rssi - ruido
            if any(o.nodo is r and o.inicio < tx.fin and o.fin > tx.inicio for o in self.tx):
                self.stats["semiduplex"] += 1
                continue
            if snr < SNR_MIN.get(r.cfg["sf"], -20):
                self.stats["debil"] += 1
                continue
            interf = [o.rssi[r] for o in self.tx if o is not tx and o.clave == tx.clave and r in o.rssi
                      and o.inicio < tx.fin and o.fin > tx.inicio]
            if interf:
                suma = 10 * math.log10(sum(10 ** (v / 10) for v in interf))
                if rssi - suma < self.modelo.captura:
                    r.rx_err += 1
                    self.stats["colision"] += 1
                    self.log("   ✗ %s: colisión (%.0f dBm contra %.0f dBm)" % (r.nombre, rssi, suma),
                             ev="colision", nodo=r.nombre, de=tx.nodo.nombre)
                    continue
            self.stats["rx"] += 1
            r.recibir(tx.pkt, rssi, snr)
            self.log("   → %s: %.0f dBm, SNR %.1f" % (r.nombre, rssi, snr), ev="rx", nodo=r.nombre,
                     de=tx.nodo.nombre, rssi=round(rssi, 1), snr=round(snr, 1))
        limite = self.ahora() - 60
        self.tx = [x for x in self.tx if x.fin > limite]

    async def bucle(self):
        while True:
            for n in self.nodos:
                n.intentar_transmitir()
            await asyncio.sleep(0.002)


class Nodo:
    def __init__(self, aire, nombre, num, x, y, puerto, d):
        self.aire, self.nombre, self.num, self.x, self.y, self.puerto, self.d = aire, nombre, num, x, y, puerto, d
        self.w = None
        self.cfg = None
        self.cola = []
        self.transmitiendo = None
        self.aire_usado = []        # (t, ms) de la última hora
        self.rx_ok = self.rx_err = self.tx_ok = 0
        self.potencia = 0
        self.ranura = 0.0
        self.limite_ms = 0

    def clave(self):
        c = self.cfg
        return (c["freq"], c["bw"], c["sf"], c["sync"]) if c else None

    def enviar(self, tipo, seq, carga):
        if self.w:
            self.w.write(trama(tipo, seq, carga))

    def resultado(self, seq, tid, estado, ms=0):
        self.enviar(TX_RESULT, seq, struct.pack("<HBH", tid, estado, ms))

    def aire_hora(self):
        t = self.aire.ahora()
        self.aire_usado = [x for x in self.aire_usado if x[0] > t - 3600]
        return sum(ms for _, ms in self.aire_usado)

    def toa(self, n):
        c = self.cfg
        return tiempo_aire_ms(c["sf"], c["bw"], c["cr"], c["pre"], n)

    def trama_host(self, tipo, seq, p):
        if tipo == HELLO:
            mac = bytes([0x02, 0x00]) + struct.pack(">I", self.num)
            self.enviar(INFO, seq, bytes([1, 2, 1]) + mac + bytes([20]) + struct.pack("<H", 1) + b"aire virtual")
        elif tipo == CONFIG and len(p) >= 14:
            freq, bw, sf, cr, sync, pre, pw = struct.unpack("<IIBBBHb", p[:14])
            banda = buscar_banda(freq, bw)
            if not banda:
                self.enviar(CONFIG_ACK, seq, bytes([1, 0]) + bytes(8))
                return
            lim = math.floor(banda[3] - (self.aire.modelo.gant - 2.15))
            self.potencia = max(2, min(pw, lim, 20))
            self.cfg = dict(freq=freq, bw=bw, sf=sf, cr=cr, sync=sync, pre=pre)
            self.ranura = (2.25 * (1 << sf) / (bw / 1000) + 7.6) / 1000
            self.limite_ms = banda[2] * 3600
            self.enviar(CONFIG_ACK, seq, struct.pack("<BbHHI", 0, self.potencia, int(self.ranura * 1000), banda[2],
                                                     self.limite_ms))
            self.aire.log("%s configurado: %.3f MHz SF%d %d kHz, %d dBm" % (self.nombre, freq / 1e6, sf, bw // 1000,
                                                                          self.potencia), ev="config", nodo=self.nombre)
        elif tipo == TX and len(p) >= 6:
            tid, base, rnd = struct.unpack("<HHH", p[:6])
            pkt = p[6:]
            if not self.cfg:
                return self.resultado(seq, tid, NOT_CONFIGURED)
            if not 0 < len(pkt) <= MAX_LORA:
                return self.resultado(seq, tid, TOO_LONG)
            if self.aire_hora() + self.toa(len(pkt)) > self.limite_ms:
                return self.resultado(seq, tid, DUTY)
            if len(self.cola) >= TXQ:
                return self.resultado(seq, tid, QUEUE_FULL)
            t = self.aire.ahora()
            espera = (base + (random.randrange(rnd) if rnd else 0)) * self.ranura
            self.cola.append(dict(id=tid, seq=seq, pkt=pkt, rnd=rnd, primero=t, cuando=t + espera))
        elif tipo == TX_CANCEL and len(p) >= 2:
            tid = struct.unpack("<H", p[:2])[0]
            for x in [x for x in self.cola if x["id"] == tid]:
                self.cola.remove(x)
                self.resultado(x["seq"], tid, CANCELLED)
                self.aire.log("%s cancela su retransmisión (otro ya lo hizo)" % self.nombre, ev="cancel",
                              nodo=self.nombre)
        elif tipo == STATUS_REQ:
            st = struct.pack("<IIIIIIBH", int(self.aire.ahora()), self.aire_hora(), self.limite_ms, self.rx_ok,
                             self.rx_err, self.tx_ok, len(self.cola), 4000)
            self.enviar(STATUS, seq, st)
        elif tipo == STANDBY:
            self.reposo()

    def reposo(self):
        for x in self.cola:
            self.resultado(x["seq"], x["id"], CANCELLED)
        self.cola, self.cfg = [], None

    def intentar_transmitir(self):
        if self.transmitiendo or not self.cfg or not self.cola:
            return
        t = self.aire.ahora()
        listos = [x for x in self.cola if x["cuando"] <= t]
        if not listos:
            return
        x = min(listos, key=lambda x: x["cuando"])
        ms = self.toa(len(x["pkt"]))
        if self.aire_hora() + ms > self.limite_ms:
            self.cola.remove(x)
            return self.resultado(x["seq"], x["id"], DUTY)
        if self.aire.canal_ocupado(self):
            self.aire.stats["ocupado"] += 1
            if t - x["primero"] > BUSY_GIVEUP_S:
                self.cola.remove(x)
                return self.resultado(x["seq"], x["id"], BUSY)
            x["cuando"] = t + self.ranura + random.randrange(x["rnd"] or 8) * self.ranura
            return
        self.cola.remove(x)
        tx = Transmision(self, x["pkt"], t, t + ms / 1000, self.clave())
        tx.item = x
        tx.ms = ms
        self.aire.oyentes(tx)
        self.aire.tx.append(tx)
        self.aire_usado.append((t, ms))
        self.transmitiendo = tx
        self.aire.stats["tx"] += 1
        self.aire.log("%s TX %s, %d B, %d ms" % (self.nombre, cabecera(x["pkt"]), len(x["pkt"]), ms), ev="tx",
                      nodo=self.nombre, bytes=len(x["pkt"]), ms=ms)
        asyncio.get_running_loop().call_later(ms / 1000, self.aire.fin_transmision, tx)

    def fin_tx(self, tx):
        self.transmitiendo = None
        self.tx_ok += 1
        self.resultado(tx.item["seq"], tx.item["id"], SENT, tx.ms)

    def recibir(self, pkt, rssi, snr):
        self.rx_ok += 1
        ms = int(self.aire.ahora() * 1000) & 0xFFFFFFFF
        meta = struct.pack("<hhiI", int(round(rssi)), int(round(snr * 4)), 0, ms)
        self.enviar(RX, 0, meta + pkt)

    async def atender(self, reader, writer):
        if self.w:                      # una sola conexión por módem, como un puerto serie
            writer.close()
            return
        self.w = writer
        self.aire.log("%s: servicio conectado" % self.nombre, ev="conectado", nodo=self.nombre)
        buf = b""
        try:
            while True:
                d = await reader.read(4096)
                if not d:
                    break
                buf += d
                while b"\0" in buf:
                    f, buf = buf.split(b"\0", 1)
                    raw = cobs_dec(f)
                    if raw and len(raw) >= 4 and struct.unpack("<H", raw[-2:])[0] == crc16(raw[:-2]):
                        self.trama_host(raw[0], raw[1], raw[2:-2])
        finally:
            self.w = None
            self.reposo()
            self.aire.log("%s: servicio desconectado" % self.nombre, ev="desconectado", nodo=self.nombre)


def resumen_enlaces(aire):
    """Tabla de quién oye a quién con LongFast, sin sombra: para revisar el escenario antes de nada."""
    m = aire.modelo
    ruido = m.ruido(250000)
    print("Enlaces (LongFast, 20 dBm, sin sombra): SNR en dB; '·' = no se oyen")
    nombres = [n.nombre for n in aire.nodos]
    ancho = max(len(x) for x in nombres) + 1
    print(" " * ancho + "".join("%8s" % x[:7] for x in nombres))
    for a in aire.nodos:
        fila = []
        for b in aire.nodos:
            if a is b:
                fila.append("%8s" % "-")
                continue
            extra = aire.extra.get(frozenset((a.nombre, b.nombre)), 0.0)
            if extra == math.inf:
                fila.append("%8s" % "·")
                continue
            pl = 20 * math.log10(869.525) - 27.55 + 10 * m.exp * math.log10(max(math.hypot(a.x - b.x, a.y - b.y), 1)) + extra
            snr = 20 + 2 * m.gant - pl - ruido
            fila.append("%8.1f" % snr if snr >= SNR_MIN[11] else "%8s" % "·")
        print(a.nombre.ljust(ancho) + "".join(fila))


async def principal(a):
    esc = json.load(open(a.escenario, encoding="utf-8"))
    if a.semilla is not None:
        random.seed(a.semilla)
    registro = open(a.registro, "a", encoding="utf-8") if a.registro else None
    aire = Aire(esc, a.puerto, registro)
    resumen_enlaces(aire)
    servidores = []
    for n in aire.nodos:
        servidores.append(await asyncio.start_server(n.atender, "127.0.0.1", n.puerto))
    procs = []
    if a.lanzar:
        os.makedirs(a.dir, exist_ok=True)
        largo = max(len(os.path.join(a.dir, n.nombre + ".sock")) for n in aire.nodos)
        if largo > 107:
            sys.exit("--dir demasiado largo para un socket Unix (%d > 107 caracteres)" % largo)
        for n in aire.nodos:
            d = n.d
            cmd = [a.nodod, "-d", "tcp://127.0.0.1:%d" % n.puerto, "-s", os.path.join(a.dir, n.nombre + ".sock"),
                   "-n", d.get("nombre_largo", n.nombre), "-c", d.get("corto", n.nombre[:4].upper())]
            cmd += ["-T", "127.0.0.1:%d" % (n.puerto + a.desplazamiento_api)]
            cmd += ["-K", os.path.join(a.dir, n.nombre + ".clave")]   # una identidad (PKI) por nodo
            if "rol" in d:
                cmd += ["-R", d["rol"]]
            cmd += a.nodod_args + d.get("args", [])
            log = open(os.path.join(a.dir, n.nombre + ".log"), "w")
            procs.append(subprocess.Popen(cmd, stdout=log, stderr=log))
        print("\nServicios arrancados. Apps:")
        for n in aire.nodos:
            print("  %-10s python3 clientes/nodo_cli.py escuchar --socket %s" % (n.nombre,
                                                                              os.path.join(a.dir, n.nombre + ".sock")))
            print("  %-10s meshtastic --host 127.0.0.1:%d --info      (API de Meshtastic)" % (
                "", n.puerto + a.desplazamiento_api))
    else:
        print("\nArranca un servicio por nodo:")
        for n in aire.nodos:
            print("  ./build/nodod -d tcp://127.0.0.1:%d -s <socket> -n %s" % (n.puerto, n.nombre))
    print(flush=True)
    parar = asyncio.Event()
    loop = asyncio.get_running_loop()
    for s in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(s, parar.set)
    tarea = asyncio.create_task(aire.bucle())

    async def vigilar():
        caidos = set()
        while True:
            for n, p in zip(aire.nodos, procs):
                if p.poll() is not None and n.nombre not in caidos:
                    caidos.add(n.nombre)
                    aire.log("¡el servicio de %s se ha parado! (código %d, mira %s)" % (
                        n.nombre, p.returncode, os.path.join(a.dir, n.nombre + ".log")), ev="caido", nodo=n.nombre)
            await asyncio.sleep(0.5)
    vigia = asyncio.create_task(vigilar())
    try:
        if a.duracion:
            await asyncio.wait_for(parar.wait(), a.duracion)
        else:
            await parar.wait()
    except asyncio.TimeoutError:
        pass
    vigia.cancel()
    for p in procs:
        p.terminate()
    for p in procs:
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
    tarea.cancel()
    for s in servidores:
        s.close()
    st = aire.stats
    print("\nResumen: %d transmisiones, %d recepciones, %d colisiones, %d perdidas por semidúplex, "
          "%d demasiado débiles, %d esperas por canal ocupado" % (st["tx"], st["rx"], st["colision"], st["semiduplex"],
                                                                  st["debil"], st["ocupado"]))
    for n in aire.nodos:
        print("  %-10s aire usado %5d ms/h, RX %d, RX con error %d, TX %d" % (n.nombre, n.aire_hora(), n.rx_ok,
                                                                              n.rx_err, n.tx_ok))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("escenario")
    ap.add_argument("--puerto", type=int, default=4600, help="puerto TCP del primer nodo (el resto, consecutivos)")
    ap.add_argument("--lanzar", action="store_true", help="arrancar un nodod por nodo")
    ap.add_argument("--nodod", default=os.path.join(RAIZ, "build", "nodod"))
    ap.add_argument("--desplazamiento-api", type=int, default=200,
                    help="API de Meshtastic de cada nodod en el puerto del módem + esto (4600 -> 4800)")
    ap.add_argument("--dir", default=os.path.join(tempfile.gettempdir(), "aire-%d" % os.getuid()),
                    help="sockets y registros de los nodod")
    ap.add_argument("--duracion", type=float, help="segundos; sin esto, hasta Ctrl-C")
    ap.add_argument("--semilla", type=int, help="semilla del azar del aire (sombra, esperas)")
    ap.add_argument("--registro", help="guardar cada suceso en JSON lines")
    ap.add_argument("--nodod-arg", dest="nodod_args", action="append", default=[],
                    help="argumento extra para todos los nodod (p. ej. --nodod-arg=-p --nodod-arg=shortfast)")
    asyncio.run(principal(ap.parse_args()))


if __name__ == "__main__":
    main()
