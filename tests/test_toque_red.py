#!/usr/bin/env python3
"""Mensajes de un toque por el aire virtual. GPL-3.0-or-later.

    python tests/test_toque_red.py      (desde la raíz del repo, después de make; ~1 min)

A manda mensajes de un toque; en B los recibe una app JSON (evento "toque") y, si está la librería meshtastic, la
librería oficial por la API de B (que sólo debe ver el respaldo de texto de los avisos importantes).
"""
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

try:
    import meshtastic.tcp_interface
    from pubsub import pub
except ImportError:
    meshtastic = None

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.join(AQUI, "..")
PUERTO = 4990


class AppJson:
    def __init__(self, ruta):
        for _ in range(150):
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(ruta)
                break
            except OSError:
                time.sleep(0.1)
        self.eventos = []
        self.lock = threading.Lock()
        threading.Thread(target=self._leer, daemon=True).start()

    def _leer(self):
        try:
            for linea in self.s.makefile("r", encoding="utf-8"):
                with self.lock:
                    self.eventos.append(json.loads(linea))
        except (OSError, ValueError):
            pass

    def pedir(self, **kw):
        kw["req"] = "r%f" % time.time()
        self.s.sendall((json.dumps(kw) + "\n").encode())
        return esperar(lambda: self.buscar(lambda e: e.get("req") == kw["req"]), 10, kw["cmd"])[0]

    def buscar(self, cond):
        with self.lock:
            return [e for e in self.eventos if cond(e)]


def esperar(cond, segundos, desc):
    t0 = time.time()
    while time.time() - t0 < segundos:
        r = cond()
        if r:
            return r
        time.sleep(0.2)
    raise AssertionError("no pasó en %d s: %s" % (segundos, desc))


def airtime(app, pid):
    return esperar(lambda: app.buscar(lambda e: e.get("event") == "tx_result" and e["id"] == pid), 30,
                   "tx_result")[0]["airtime_ms"]


def main():
    d = tempfile.mkdtemp(prefix="toque-", dir="/tmp")
    esc = os.path.join(d, "esc.json")
    json.dump({"modelo": {"exponente": 3.0, "sombra_db": 0},
               "nodos": [{"nombre": "a", "x": 0, "y": 0, "nombre_largo": "Puesto 4", "corto": "P4"},
                         {"nombre": "b", "x": 800, "y": 0, "nombre_largo": "Postor", "corto": "PO"}]},
              open(esc, "w"))
    aire = subprocess.Popen([sys.executable, "-I", os.path.join(RAIZ, "simulador", "aire.py"), esc, "--lanzar",
                             "--dir", d, "--puerto", str(PUERTO), "--semilla", "3", "--duracion", "200"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    fallo = None
    iface = None
    notas = []
    textos_lib, otros_lib = [], []

    def al_recibir(packet, interface):   # referencias débiles en pypubsub: función con nombre
        dec = packet.get("decoded", {})
        (textos_lib if dec.get("portnum") == "TEXT_MESSAGE_APP" else otros_lib).append(packet)
    try:
        a = AppJson(os.path.join(d, "a.sock"))
        b = AppJson(os.path.join(d, "b.sock"))
        esperar(lambda: a.pedir(cmd="info")["ready"] and b.pedir(cmd="info")["ready"], 20, "nodos listos")
        if meshtastic:
            pub.subscribe(al_recibir, "meshtastic.receive")
            iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=PUERTO + 1 + 200)
        else:
            notas.append("SALTADA la parte de la app oficial: falta la librería meshtastic")
        time.sleep(3)

        # 1. pieza abatida: 5 bytes de carga, B la recibe estructurada
        r = a.pedir(cmd="send_toque", codigo=1, puesto=4, especie=1, cantidad=1)
        assert r["ok"] and r["bytes"] == 5 and "text_id" not in r, r
        ev = esperar(lambda: b.buscar(lambda e: e.get("event") == "toque" and e["toque"]["codigo"] == 1), 30,
                     "B recibe el toque")[0]
        assert ev["toque"] == {"codigo": 1, "version": 1, "conocido": True, "puesto": 4, "especie": 1,
                               "cantidad": 1}, ev
        assert ev["text"] == "Res abatida, jabalí (puesto 4)" and ev["from"] == "!a1000001", ev
        t_toque = airtime(a, r["id"])
        print("1 OK: pieza abatida (5 bytes) recibida estructurada:", ev["text"])

        # comparación con el mismo aviso como texto
        time.sleep(3)
        r2 = a.pedir(cmd="send_text", text="Pieza abatida en el puesto 4, un jabalí")
        t_texto = airtime(a, r2["id"])
        assert t_toque < t_texto, (t_toque, t_texto)
        print("  tiempo en el aire: toque %d ms, texto %d ms (%d %% menos)" %
              (t_toque, t_texto, round(100 * (t_texto - t_toque) / t_texto)))

        # 2. fin de batida: toque + texto de respaldo, con confirmación
        time.sleep(3)
        r = a.pedir(cmd="send_toque", codigo=5)
        assert r["ok"] and r["bytes"] == 2 and "text_id" in r, r
        esperar(lambda: b.buscar(lambda e: e.get("event") == "toque" and e["toque"]["codigo"] == 5), 30, "toque fin")
        esperar(lambda: b.buscar(lambda e: e.get("event") == "text" and e["text"].startswith("Fin: descargar")), 30,
                "texto de respaldo")
        esperar(lambda: a.buscar(lambda e: e.get("event") == "ack" and e["id"] == r["id"]), 40, "ACK del toque")
        fin_id = r["id"]
        print("2 OK: fin de batida: toque + respaldo de texto, confirmado")

        # 3. B contesta "recibido" al fin de batida, con reply_id
        r = b.pedir(cmd="send_toque", codigo=9, contesta=5, reply_id=fin_id, to="!a1000001", want_ack=False)
        assert r["ok"], r
        ev = esperar(lambda: a.buscar(lambda e: e.get("event") == "toque" and e["toque"]["codigo"] == 9), 30,
                     "recibido")[0]
        assert ev["reply_id"] == fin_id and ev["toque"]["contesta"] == 5 and ev.get("pki") is True, ev
        print("3 OK: 'recibido' directo (PKI) con reply_id:", ev["text"])

        # 4. emergencia: sin posición se rechaza; con posición llega con ella y como texto
        assert not a.pedir(cmd="send_toque", codigo=8)["ok"]
        time.sleep(2)
        r = a.pedir(cmd="send_toque", codigo=8, lat=40.41678, lon=-3.70379)
        assert r["ok"] and "text_id" in r, r
        ev = esperar(lambda: b.buscar(lambda e: e.get("event") == "toque" and e["toque"]["codigo"] == 8), 30,
                     "emergencia")[0]
        assert abs(ev["toque"]["lat"] - 40.41678) < 1e-6 and abs(ev["toque"]["lon"] + 3.70379) < 1e-6, ev
        esperar(lambda: b.buscar(lambda e: e.get("event") == "text" and e["text"].startswith("EMERGENCIA")), 30,
                "texto de emergencia")
        print("4 OK: emergencia con posición y respaldo de texto")

        # 5. la app oficial en B: ve los respaldos de texto; los toques le llegan como PRIVATE_APP (no los muestra)
        if iface:
            esperar(lambda: {"Fin", "EMERGENCIA"} <=
                    {p["decoded"].get("text", "").split(":")[0] for p in textos_lib}, 10, "la librería ve los textos")
            assert not [p for p in textos_lib if p["decoded"].get("text", "").startswith(("Pieza abatida,", "Res abatida,"))], textos_lib
            assert [p for p in otros_lib if p["decoded"].get("portnum") == "PRIVATE_APP"], otros_lib
            print("5 OK: la app oficial ve los avisos importantes como texto y no el resto")
    except AssertionError as ex:
        fallo = ex
        if os.environ.get("DEPURA"):
            for e in b.eventos:
                if e.get("event") in ("text", "toque", "ack"):
                    print("  B:", e)
    finally:
        if iface:
            iface.close()
        aire.send_signal(signal.SIGINT)
        salida, _ = aire.communicate(timeout=20)
    for n in notas:
        print(n)
    if fallo:
        print("FALLO:", fallo)
        print(salida[-3000:])
        sys.exit(1)
    print("OK: mensajes de un toque por la red")


if __name__ == "__main__":
    main()
