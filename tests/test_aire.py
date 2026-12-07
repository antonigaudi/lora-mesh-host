#!/usr/bin/env python3
"""Prueba de red con el aire virtual: tres nodod reales en línea (A - B - C, 4 km entre cada uno).
A y C no se oyen: un texto de A tiene que llegar a C porque B lo retransmite. GPL-3.0-or-later.
    python3 -I tests/test_aire.py      (desde la raíz del repo, después de make; tarda unos 20 s: LongFast en tiempo real)
"""
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.join(AQUI, "..")


def conectar(ruta):
    for _ in range(100):
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(ruta)
            s.settimeout(0.2)
            return s
        except OSError:
            time.sleep(0.1)
    raise AssertionError("no se pudo conectar a " + ruta)


class App:
    def __init__(self, ruta):
        self.s = conectar(ruta)
        self.buf = b""
        self.eventos = []

    def leer(self):
        try:
            d = self.s.recv(65536)
            self.buf += d
        except socket.timeout:
            pass
        while b"\n" in self.buf:
            linea, self.buf = self.buf.split(b"\n", 1)
            self.eventos.append(json.loads(linea))

    def orden(self, **kw):
        self.s.sendall((json.dumps(kw) + "\n").encode())


def esperar(apps, cond, segundos, desc):
    t0 = time.time()
    while time.time() - t0 < segundos:
        for a in apps:
            a.leer()
        if cond():
            return
    raise AssertionError("no pasó en %d s: %s" % (segundos, desc))


def main():
    d = tempfile.mkdtemp()
    aire = subprocess.Popen([sys.executable, "-I", os.path.join(RAIZ, "simulador", "aire.py"),
                             os.path.join(RAIZ, "simulador", "escenarios", "linea.json"), "--lanzar", "--dir", d,
                             "--puerto", "4650", "--semilla", "1", "--duracion", "120"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    fallo = None
    try:
        a, b, c = (App(os.path.join(d, n + ".sock")) for n in "abc")

        def listos():
            for x in (a, b, c):
                x.orden(cmd="info", req="i")
            time.sleep(0.3)
            for x in (a, b, c):
                x.leer()
            return all(any(e.get("req") == "i" and e.get("ready") for e in x.eventos) for x in (a, b, c))

        esperar([], listos, 20, "los tres nodos listos")
        # que pasen las presentaciones (NodeInfo) del arranque antes de medir
        time.sleep(6)
        for x in (a, b, c):
            x.leer()
            x.eventos.clear()

        a.orden(cmd="send_text", text="pieza hacia el puesto 3", req="t")
        esperar([a, b, c], lambda: any(e.get("event") == "text" for e in c.eventos), 30, "el texto llega a C")
        tb = [e for e in b.eventos if e.get("event") == "text"]
        tc = [e for e in c.eventos if e.get("event") == "text"]
        assert tb and tb[0]["hop_limit"] == 3 and tb[0]["from"] == "!a1000001", tb   # B lo oye directo
        assert tc[0]["text"] == "pieza hacia el puesto 3" and tc[0]["hop_start"] == 3 and tc[0]["hop_limit"] == 2, tc
        assert tc[0]["from"] == "!a1000001", tc
        res = [e for e in a.eventos if e.get("event") == "tx_result"]
        assert res and res[0]["status"] == "sent", res
        # ni duplicados en C, ni A procesa el eco de B como mensaje nuevo
        time.sleep(4)
        for x in (a, c):
            x.leer()
        assert len([e for e in c.eventos if e.get("event") == "text"]) == 1, c.eventos
        assert not [e for e in a.eventos if e.get("event") == "text"], a.eventos
        print("OK: A → B → C con un salto; sin duplicados")
    except AssertionError as ex:
        fallo = ex
    finally:
        aire.send_signal(signal.SIGINT)
        salida, _ = aire.communicate(timeout=15)
    if fallo:
        print("FALLO:", fallo)
        print(salida)
        sys.exit(1)
    print("\n".join(l for l in salida.splitlines() if "TX" in l or "→" in l or "✗" in l or "Resumen" in l))


if __name__ == "__main__":
    main()
