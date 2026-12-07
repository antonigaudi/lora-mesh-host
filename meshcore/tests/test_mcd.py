#!/usr/bin/env python3
"""mcd (servicio MeshCore) de punta a punta por el aire virtual. GPL-3.0-or-later.

    python3 meshcore/tests/test_mcd.py      (desde la raíz del repo, después de make -C meshcore; ~1,5 min)

Tres mcd en línea, A - R - C, a 2,5 km (con 14 dBm, SF8 y 62,5 kHz no llegan a 5 km): A y C no se oyen y R es repetidor. Comprueba con la misma API JSON que nodod:
anuncios (nodeinfo, position), canal Public y "#caza", directo con ACK y camino aprendido, toques por GRP_DATA,
historial, forget, y que los contactos y la clave sobreviven a un reinicio.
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

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.join(AQUI, "..", "..")
MCD = os.path.join(AQUI, "..", "build", "mcd")
PUERTO = 4930


class AppJson:
    def __init__(self, ruta):
        for _ in range(150):
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(ruta)
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise AssertionError("no se puede conectar a " + ruta)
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

    def evento(self, nombre, cond=lambda e: True, segundos=30):
        return esperar(lambda: self.buscar(lambda e: e.get("event") == nombre and cond(e)), segundos, nombre)[0]

    def cerrar(self):
        self.s.close()


def esperar(cond, segundos, desc):
    t0 = time.time()
    while time.time() - t0 < segundos:
        r = cond()
        if r:
            return r
        time.sleep(0.2)
    raise AssertionError("no pasó en %d s: %s" % (segundos, desc))


def lanzar(d, n, nombre, extra):
    est = os.path.join(d, n)
    log = open(os.path.join(d, n + ".log"), "a")
    sock = os.path.join(d, n + ".sock")
    p = subprocess.Popen([MCD, "-d", "tcp://127.0.0.1:%d" % (PUERTO + "arc".index(n)), "-s", sock, "-n", nombre,
                          "-E", est, "-C", "#caza", "-T", "off", "-v"] + extra, stdout=log, stderr=subprocess.STDOUT)
    return p, sock


def main():
    d = tempfile.mkdtemp(prefix="mcd-", dir="/tmp")
    esc = os.path.join(d, "esc.json")
    json.dump({"modelo": {"exponente": 3.3, "sombra_db": 0},
               "nodos": [{"nombre": "a", "x": 0, "y": 0}, {"nombre": "r", "x": 2500, "y": 0},
                         {"nombre": "c", "x": 5000, "y": 0}]}, open(esc, "w"))
    aire = subprocess.Popen([sys.executable, os.path.join(RAIZ, "simulador", "aire.py"), esc, "--puerto", str(PUERTO),
                             "--semilla", "7"], stdout=open(os.path.join(d, "aire.log"), "w"), stderr=subprocess.STDOUT)
    procs = {}
    try:
        time.sleep(1.5)
        procs["a"], sa = lanzar(d, "a", "Puesto 4", ["-L", "40.123456,-3.5"])
        procs["r"], sr = lanzar(d, "r", "Repe Cerro", ["-R", "repeater"])
        procs["c"], sc = lanzar(d, "c", "Base", ["-D", "on"])
        a, r, c = AppJson(sa), AppJson(sr), AppJson(sc)
        for app in (a, r, c):
            listo(app)
        ia, ic = a.pedir(cmd="info"), c.pedir(cmd="info")
        assert ia["network"] == "meshcore" and ia["long_name"] == "Puesto 4" and ia["role"] == "client"
        assert [ch["name"] for ch in ia["channels"]] == ["Public", "#caza"], ia["channels"]
        print("ok  info:", ia["node"], ic["node"])

        # anuncios: A y C se conocen a través de R (inundación, 1 salto)
        # A y C no se oyen (nodo oculto): sus anuncios pueden chocar en R. Como haría alguien con la app, se repite
        # el anuncio si no ha llegado.
        conocer(a, c, ia["node"])
        conocer(c, a, ic["node"])
        conocer(r, a, r.pedir(cmd="info")["node"])
        n = c.evento("nodeinfo", lambda e: e["from"] == ia["node"], 40)
        assert n["long_name"] == "Puesto 4" and n["short_name"] == "Pues" and n["hops"] == 1, n
        assert n["node_type"] == "chat" and n["public_key"] == ia["public_key"]
        p = c.evento("position", lambda e: e["from"] == ia["node"])
        assert abs(p["lat"] - 40.123456) < 1e-6 and abs(p["lon"] + 3.5) < 1e-6, p
        nodos = {x["node"]: x for x in a.pedir(cmd="nodes")["nodes"]}
        assert nodos[ic["node"]]["long_name"] == "Base" and nodos[ic["node"]]["path"] is None
        assert any(x["node_type"] == "repeater" for x in nodos.values())
        print("ok  anuncios a través del repetidor, posición en el anuncio")

        # canal Public con ACK implícito (A oye a R repetirlo)
        rq = a.pedir(cmd="send_text", text="buenos días", to="^all", want_ack=True)
        assert rq["ok"], rq
        ack = a.evento("ack", lambda e: e["id"] == rq["id"])
        assert ack["error"] == 0 and ack["implicit"], ack
        t = c.evento("text", lambda e: e["text"] == "buenos días")
        assert t["from"] == ia["node"] and t["from_name"] == "Puesto 4" and t["to"] == "^all" and t["channel"] == 0
        assert t["hops"] == 1, t
        a.evento("tx_result", lambda e: e["id"] == rq["id"] and e["status"] == "sent")
        print("ok  canal Public: texto, remitente por nombre, ACK implícito")

        # canal "#caza" (índice 1)
        rq = c.pedir(cmd="send_text", text="¿alguien en el 4?", to="^all", channel=1)
        t = a.evento("text", lambda e: e["text"] == "¿alguien en el 4?")
        assert t["channel"] == 1 and t["from"] == ic["node"], t
        print("ok  canal #caza")

        # directo: el primero por inundación; vuelve el camino y el ACK
        rq = a.pedir(cmd="send_text", text="hola Base", to=ic["node"], want_ack=True)
        assert rq["ok"], rq
        t = c.evento("text", lambda e: e["text"] == "hola Base")
        assert t["from"] == ia["node"] and t["to"] == ic["node"] and t.get("pki"), t
        ack = a.evento("ack", lambda e: e["id"] == rq["id"])
        assert ack["error"] == 0 and not ack["implicit"] and ack["from"] == ic["node"], ack
        path = a.evento("path", lambda e: e["node"] == ic["node"])
        assert path["path_hops"] == 1 and path["path"] == ir_hash(r), path
        # C aprende el camino de vuelta (PATH recíproco, ya en directo); el segundo va en directo por R
        path = c.evento("path", lambda e: e["node"] == ia["node"])
        assert path["path_hops"] == 1 and path["path"] == ir_hash(r), path
        rq = c.pedir(cmd="send_text", text="te recibo", to=ia["node"])
        t = a.evento("text", lambda e: e["text"] == "te recibo")
        assert t["hops"] is None, t   # llegó en directo (por camino), sin contar saltos
        ack = c.evento("ack", lambda e: e["id"] == rq["id"])
        assert ack["error"] == 0, ack
        print("ok  directos: ACK, camino aprendido, luego en directo")

        # toques: GRP_DATA en el canal; fin de cacería con respaldo de texto
        rq = a.pedir(cmd="send_toque", codigo=1, puesto=4, especie=1, cantidad=1)
        assert rq["ok"] and rq["bytes"] > 0 and "text_id" not in rq, rq
        tq = c.evento("toque", lambda e: e["id"] and e["toque"]["codigo"] == 1)
        assert tq["toque"]["puesto"] == 4 and tq["portnum"] == 256 and tq["text"] and tq["from"] == ia["node"], tq
        rq = a.pedir(cmd="send_toque", codigo=8, lat=40.1, lon=-3.5)
        assert rq["ok"] and "text_id" in rq, rq
        c.evento("toque", lambda e: e["toque"]["codigo"] == 8)
        c.evento("text", lambda e: e["id"] and "Puesto 4" == e.get("from_name") and e["text"] != "buenos días"
                 and e["channel"] == 0 and "emergencia" in e["text"].lower())
        r1 = a.pedir(cmd="send_toque", codigo=1, to=ic["node"])
        assert not r1["ok"], r1
        print("ok  toques por GRP_DATA y respaldo de texto")

        # errores con el mismo formato que nodod
        assert not a.pedir(cmd="send_text", text="x", to="!00000001")["ok"]
        assert not a.pedir(cmd="send_text", text="x", to="mal")["ok"]
        assert not a.pedir(cmd="send_position", lat=1, lon=2)["ok"]
        assert not a.pedir(cmd="history")["ok"]   # A sin -D
        assert a.pedir(cmd="nada")["error"] == "cmd desconocido"
        print("ok  errores")

        # historial en C (-D)
        h = c.pedir(cmd="history", limit=50)
        textos = [m.get("text") for m in h["messages"]]
        assert "buenos días" in textos and "hola Base" in textos and "te recibo" in textos, textos
        assert any(m.get("toque") for m in h["messages"])
        hp = c.pedir(cmd="history", peer=ia["node"])
        assert {m["text"] for m in hp["messages"] if "text" in m} >= {"hola Base", "te recibo"}, hp
        print("ok  historial")

        # paquetes crudos para quien los pide
        c.pedir(cmd="subscribe", packets=True)
        a.pedir(cmd="advert")
        pk = c.evento("packet", lambda e: e["type"] == "ADVERT")
        assert pk["route"] == "flood" and pk["raw"], pk
        print("ok  subscribe / packet, advert a mano")

        # reinicio de A: misma clave y contactos guardados (manda en directo sin oír otro anuncio)
        a.cerrar()
        procs["a"].send_signal(signal.SIGTERM)
        procs["a"].wait(10)
        procs["a"], sa = lanzar(d, "a", "Puesto 4", ["-A", "0"])
        a = AppJson(sa)
        listo(a)
        ia2 = a.pedir(cmd="info")
        assert ia2["node"] == ia["node"] and ia2["public_key"] == ia["public_key"]
        nodos = {x["node"]: x for x in a.pedir(cmd="nodes")["nodes"]}
        assert nodos[ic["node"]]["path"] == ir_hash(r), nodos[ic["node"]]
        rq = a.pedir(cmd="send_text", text="he vuelto", to=ic["node"])
        assert rq["ok"], rq
        c.evento("text", lambda e: e["text"] == "he vuelto")
        assert a.evento("ack", lambda e: e["id"] == rq["id"])["error"] == 0
        print("ok  reinicio: clave y contactos (con camino) guardados")

        # forget
        assert a.pedir(cmd="forget", to=ic["node"])["ok"]
        assert not a.pedir(cmd="send_text", text="x", to=ic["node"])["ok"]
        print("ok  forget")
        print("test_mcd: todo bien")
    finally:
        for p in procs.values():
            p.send_signal(signal.SIGTERM)
        for p in procs.values():
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
        aire.terminate()
        aire.wait(5)


def conocer(origen, destino, nodo, intentos=4):
    for _ in range(intentos):
        try:
            destino.evento("nodeinfo", lambda e: e["from"] == nodo, 20)
            return
        except AssertionError:
            origen.pedir(cmd="advert")
    destino.evento("nodeinfo", lambda e: e["from"] == nodo, 20)


def listo(app):
    esperar(lambda: app.pedir(cmd="info")["ready"], 20, "módem listo")


def ir_hash(app):
    """Primer byte de la clave del repetidor, en hexadecimal (el hash del camino)."""
    import base64
    return "%02x" % base64.b64decode(app.pedir(cmd="info")["public_key"])[0]


if __name__ == "__main__":
    main()
