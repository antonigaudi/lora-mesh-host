#!/usr/bin/env python3
"""mcd visto por la librería oficial de Meshtastic (lo mismo que ve una app de Meshtastic): red MeshCore por la API de cliente.
GPL-3.0-or-later.

    pip install meshtastic                              (en un entorno virtual)
    python meshcore/tests/test_mcd_api.py               (desde la raíz del repo, después de make -C meshcore; ~1 min)

Dos mcd a 1 km en el aire virtual: A lo maneja la librería de Meshtastic por la API TCP; B, una app JSON.
"""
import base64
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
    from meshtastic.protobuf import portnums_pb2
    from pubsub import pub
except ImportError:
    print("SALTADA: falta la librería meshtastic (pip install meshtastic)")
    sys.exit(0)

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.join(AQUI, "..", "..")
MCD = os.path.join(AQUI, "..", "build", "mcd")
PUERTO = 4960
API_A = 4964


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


def main():
    d = tempfile.mkdtemp(prefix="mcdapi-", dir="/tmp")
    esc = os.path.join(d, "esc.json")
    json.dump({"modelo": {"exponente": 3.0, "sombra_db": 0},
               "nodos": [{"nombre": "a", "x": 0, "y": 0}, {"nombre": "b", "x": 1000, "y": 0}]}, open(esc, "w"))
    aire = subprocess.Popen([sys.executable, os.path.join(RAIZ, "simulador", "aire.py"), esc, "--puerto", str(PUERTO),
                             "--semilla", "3"], stdout=open(os.path.join(d, "aire.log"), "w"), stderr=subprocess.STDOUT)
    procs = []
    iface = None
    recibidos = []

    def al_recibir(packet, interface):   # pypubsub guarda referencias débiles: nada de lambdas
        recibidos.append(packet)
    pub.subscribe(al_recibir, "meshtastic.receive")
    fallo = None
    try:
        time.sleep(1.5)
        for n, nombre, extra in (("a", "Puesto 7", ["-T", "127.0.0.1:%d" % API_A]), ("b", "Base", ["-T", "off"])):
            procs.append(subprocess.Popen([MCD, "-d", "tcp://127.0.0.1:%d" % (PUERTO + "ab".index(n)), "-s",
                                           os.path.join(d, n + ".sock"), "-n", nombre, "-E", os.path.join(d, n),
                                           "-C", "#caza", "-v"] + extra,
                                          stdout=open(os.path.join(d, n + ".log"), "w"), stderr=subprocess.STDOUT))
        a, b = AppJson(os.path.join(d, "a.sock")), AppJson(os.path.join(d, "b.sock"))
        esperar(lambda: b.pedir(cmd="info")["ready"], 20, "B listo")
        ib = b.pedir(cmd="info")
        num_b = int(ib["node"][1:], 16)
        # los anuncios de arranque (2-15 s)
        esperar(lambda: b.buscar(lambda e: e.get("event") == "nodeinfo"), 40, "B oye a A")
        esperar(lambda: a.buscar(lambda e: e.get("event") == "nodeinfo"), 40, "A oye a B")

        # 1. conexión y configuración inicial
        iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API_A)
        ia = a.pedir(cmd="info")
        num_a = int(ia["node"][1:], 16)
        assert iface.myInfo.my_node_num == num_a, iface.myInfo
        assert iface.metadata.firmware_version.endswith(".meshcore"), iface.metadata
        lora = iface.localNode.localConfig.lora
        assert lora.region == 3 and lora.spread_factor == 8 and lora.bandwidth == 62, lora
        assert abs(lora.override_frequency - 869.618) < 1e-3, lora
        canales = [c.settings.name for c in iface.localNode.channels if c.role]
        assert canales == ["Public", "#caza"], canales
        assert iface.getLongName() == "Puesto 7"
        print("1 OK: la librería se conecta; firmware .meshcore, radio y canales de MeshCore")

        # 2. B en la lista de nodos, con su clave
        nb = iface.nodes.get(ib["node"])
        assert nb and nb["user"]["longName"] == "Base", iface.nodes
        assert base64.b64decode(nb["user"]["publicKey"]) == base64.b64decode(ib["public_key"])
        print("2 OK: los contactos de MeshCore son nodos de la app")

        # 3. texto a todos: B lo recibe por MeshCore (con el nombre delante, como MeshCore)
        acks = []
        acks_canal = []
        iface.sendData("pieza hacia el arroyo".encode(), "^all", portNum=portnums_pb2.PortNum.TEXT_MESSAGE_APP,
                       wantAck=True, onResponse=acks_canal.append, onResponseAckPermitted=True)
        t = esperar(lambda: b.buscar(lambda e: e.get("event") == "text" and e["text"] == "pieza hacia el arroyo"), 30,
                    "B recibe el texto")[0]
        assert t["from"] == ia["node"] and t["from_name"] == "Puesto 7", t
        # B es cliente y no repite: no hay repetición que oír, pero la app debe verlo enviado, no fallido
        ack = esperar(lambda: acks_canal, 60, "respuesta al texto de canal")[0]
        assert ack["from"] == num_a and ack["decoded"]["routing"]["errorReason"] == "NONE", ack
        print("3 OK: texto de canal de la app -> GRP_TXT; sin repetidor queda enviado, no fallido")

        # 4. B escribe en #caza: llega a la librería en el canal 1, con B como remitente
        b.pedir(cmd="send_text", text="recibido desde B", to="^all", channel=1)
        p = esperar(lambda: [p for p in recibidos if p["decoded"].get("text") == "recibido desde B"], 30,
                    "la librería recibe el texto de B")[0]
        assert p["from"] == num_b and p["toId"] == "^all" and p.get("channel") == 1, p
        print("4 OK: GRP_TXT -> texto de canal, remitente por nombre, sin el nombre delante")

        # 5. directo a B con want_ack: ACK de B
        iface.sendData("solo para B".encode(), ib["node"], portNum=portnums_pb2.PortNum.TEXT_MESSAGE_APP,
                       wantAck=True, onResponse=acks.append, onResponseAckPermitted=True)
        esperar(lambda: b.buscar(lambda e: e.get("event") == "text" and e["text"] == "solo para B"), 30,
                "B recibe el directo")
        ack = esperar(lambda: [x for x in acks if x.get("from") == num_b], 40, "ACK de B")[0]
        assert ack["decoded"]["routing"]["errorReason"] == "NONE", ack
        print("5 OK: directo -> TXT_MSG confirmado por el destino")

        # 6. B manda un directo a A: llega a la librería como directo cifrado
        b.pedir(cmd="send_text", text="directo a A", to=ia["node"])
        p = esperar(lambda: [p for p in recibidos if p["decoded"].get("text") == "directo a A"], 30,
                    "la librería recibe el directo")[0]
        assert p["from"] == num_b and p["to"] == num_a and p.get("pkiEncrypted"), p
        print("6 OK: TXT_MSG -> directo para la app")

        # 7. toque (PRIVATE_APP) de la app -> GRP_DATA -> toque en B con el remitente
        toque = bytes([0x11, 0x01, 0x01, 0x04])   # vale cualquier carga: B la decodifica si es un toque
        iface.sendData(toque, "^all", portNum=portnums_pb2.PortNum.PRIVATE_APP)
        esperar(lambda: b.buscar(lambda e: e.get("event") in ("toque", "data")), 30, "B recibe el toque")
        b.pedir(cmd="send_toque", codigo=1, puesto=3)
        p = esperar(lambda: [p for p in recibidos if p["decoded"].get("portnum") == "PRIVATE_APP"], 30,
                    "la librería recibe el toque de B")[0]
        assert p["from"] == num_b, p
        print("7 OK: PRIVATE_APP <-> GRP_DATA con remitente")
    except AssertionError as ex:
        fallo = ex
    finally:
        if iface:
            iface.close()
        for p in procs:
            p.send_signal(signal.SIGTERM)
        for p in procs:
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
        aire.terminate()
        aire.wait(5)
    if fallo:
        print("FALLO:", fallo)
        for n in ("a", "b"):
            print("==", n)
            print(open(os.path.join(d, n + ".log")).read()[-2000:])
        sys.exit(1)
    print("test_mcd_api: todo bien")


if __name__ == "__main__":
    main()
