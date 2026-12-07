#!/usr/bin/env python3
"""Compatibilidad con las apps oficiales: la librería oficial de Python de Meshtastic (la misma que usa su CLI)
contra un nodod del aire virtual. GPL-3.0-or-later.

    pip install meshtastic           (en un entorno virtual)
    python tests/test_api_mt.py      (desde la raíz del repo, después de make; tarda ~1 min, LongFast en tiempo real)

Dos nodos a 1 km: A (lo maneja la librería de Meshtastic por la API TCP) y B (lo maneja una app JSON).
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
    from meshtastic.protobuf import portnums_pb2
    from pubsub import pub
except ImportError:
    print("SALTADA: falta la librería meshtastic (pip install meshtastic)")
    sys.exit(0)

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.join(AQUI, "..")
PUERTO = 4950
API_A = PUERTO + 200
NUM_A, NUM_B = 0xA1000001, 0xA1000002


class AppJson:
    """App JSON en el nodo B, leyendo en un hilo."""
    def __init__(self, ruta):
        for _ in range(100):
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
        for linea in self.s.makefile("r", encoding="utf-8"):
            with self.lock:
                self.eventos.append(json.loads(linea))

    def orden(self, **kw):
        self.s.sendall((json.dumps(kw) + "\n").encode())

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
    d = tempfile.mkdtemp(prefix="api-", dir="/tmp")
    esc = os.path.join(d, "esc.json")
    json.dump({"modelo": {"exponente": 3.0, "sombra_db": 0},
               "nodos": [{"nombre": "a", "x": 0, "y": 0, "nombre_largo": "Nodo A", "corto": "A"},
                         {"nombre": "b", "x": 1000, "y": 0, "nombre_largo": "Nodo B", "corto": "B"}]},
              open(esc, "w"))
    aire = subprocess.Popen([sys.executable, "-I", os.path.join(RAIZ, "simulador", "aire.py"), esc, "--lanzar",
                             "--dir", d, "--puerto", str(PUERTO), "--semilla", "5", "--duracion", "240"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    fallo = None
    iface = None
    recibidos = []

    def al_recibir(packet, interface):   # pypubsub guarda referencias débiles: nada de lambdas
        recibidos.append(packet)
    pub.subscribe(al_recibir, "meshtastic.receive.text")
    try:
        b = AppJson(os.path.join(d, "b.sock"))
        time.sleep(3)
        # 1. conexión y configuración inicial
        iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API_A)
        assert iface.myInfo.my_node_num == NUM_A, iface.myInfo
        assert iface.metadata.firmware_version.startswith("2.8.4"), iface.metadata
        assert iface.localNode.localConfig.lora.region == 3, iface.localNode.localConfig.lora   # EU_868
        assert iface.localNode.channels[0].settings.psk == b"\x01", iface.localNode.channels[0]
        assert iface.getLongName() == "Nodo A"
        print("1 OK: la librería de Meshtastic se conecta y lee nodo, metadatos, configuración y canales")

        # 2. B aparece en la lista de nodos (sale de su NodeInfo de arranque)
        iface.close()
        time.sleep(1)
        iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API_A)
        assert "!a1000002" in iface.nodes and iface.nodes["!a1000002"]["user"]["longName"] == "Nodo B", iface.nodes
        print("2 OK: el nodo B está en la lista de nodos con su nombre")

        # 3. texto a todos con want_ack: B lo recibe y la librería recibe el ACK implícito
        acks = []
        iface.sendData("pieza hacia el arroyo".encode(), "^all", portNum=portnums_pb2.PortNum.TEXT_MESSAGE_APP,
                       wantAck=True, onResponse=acks.append, onResponseAckPermitted=True)
        esperar(lambda: b.buscar(lambda e: e.get("event") == "text" and e["text"] == "pieza hacia el arroyo"), 30,
                "B recibe el texto de la app de Meshtastic")
        esperar(lambda: acks, 40, "ACK implícito en la librería")
        assert acks[0]["decoded"]["routing"]["errorReason"] == "NONE", acks[0]
        print("3 OK: difusión con ACK implícito")

        # 4. B escribe a todos: lo recibe la librería
        b.orden(cmd="send_text", text="recibido desde B", req="t")
        esperar(lambda: [p for p in recibidos if p["decoded"].get("text") == "recibido desde B"], 30,
                "la librería recibe el texto de B")
        p = [p for p in recibidos if p["decoded"].get("text") == "recibido desde B"][0]
        assert p["fromId"] == "!a1000002" and p["toId"] == "^all", p
        print("4 OK: la librería recibe los textos de la red")

        # 5. mensaje directo a B con want_ack: ACK de verdad desde B
        acks.clear()
        iface.sendData("solo para B".encode(), "!a1000002", portNum=portnums_pb2.PortNum.TEXT_MESSAGE_APP,
                       wantAck=True, onResponse=acks.append, onResponseAckPermitted=True)
        esperar(lambda: b.buscar(lambda e: e.get("event") == "text" and e["text"] == "solo para B"), 30,
                "B recibe el mensaje directo")
        esperar(lambda: [a for a in acks if a.get("from") == NUM_B], 40, "ACK de B")
        a = [a for a in acks if a.get("from") == NUM_B][0]
        assert a["decoded"]["routing"]["errorReason"] == "NONE", a
        print("5 OK: mensaje directo confirmado por el destino")

        # 6. B manda un directo a A con want_ack: A (nuestro núcleo) confirma
        b.orden(cmd="send_text", text="directo a A", to="!a1000001", want_ack=True, req="d")
        r = esperar(lambda: b.buscar(lambda e: e.get("req") == "d"), 5, "respuesta")[0]
        esperar(lambda: b.buscar(lambda e: e.get("event") == "ack" and e["id"] == r["id"] and e["from"] == "!a1000001"),
                40, "ACK de A en B")
        esperar(lambda: [p for p in recibidos if p["decoded"].get("text") == "directo a A"], 5,
                "la librería recibe el directo")
        print("6 OK: los directos que llegan a A se confirman y llegan a la librería")
    except AssertionError as ex:
        fallo = ex
    finally:
        if iface:
            iface.close()
        aire.send_signal(signal.SIGINT)
        salida, _ = aire.communicate(timeout=20)
    if fallo:
        print("FALLO:", fallo)
        print(salida[-4000:])
        sys.exit(1)
    print("OK: API de Meshtastic compatible con la librería oficial")


if __name__ == "__main__":
    main()
