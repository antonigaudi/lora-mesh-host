#!/usr/bin/env python3
"""Posición del nodo: la del host (el GPS del móvil que la app manda a su propio nodo) o una fija (repetidor, refugio;
desde la app o con nodod -L). El núcleo la reparte sola, con la precisión de cada canal. GPL-3.0-or-later.

    pip install meshtastic           (en un entorno virtual)
    python tests/test_posicion.py    (desde la raíz del repo, después de make; ~1 min)

A lo maneja la librería oficial de Python de Meshtastic (como la app), B escucha con una app JSON y C es un repetidor
con posición fija (-L).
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
    from meshtastic.protobuf import admin_pb2, channel_pb2, mesh_pb2, portnums_pb2
except ImportError:
    print("SALTADA: falta la librería meshtastic (pip install meshtastic)")
    sys.exit(0)

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.join(AQUI, "..")
PUERTO = 5030
API_A = PUERTO + 200
NUM_A = 0xA1000001
PASO_13 = 2 ** 19 / 1e7   # 13 bits de precisión: rejilla de ~0,052 grados (~5 km); error máximo, la mitad


class AppJson:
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

    def posiciones(self, de):
        with self.lock:
            return [e for e in self.eventos if e.get("event") == "position" and e["from"] == de and "lat" in e]


def esperar(cond, segundos, desc):
    t0 = time.time()
    while time.time() - t0 < segundos:
        r = cond()
        if r:
            return r
        time.sleep(0.2)
    raise AssertionError("no pasó en %d s: %s" % (segundos, desc))


def gps_del_movil(iface, lat, lon, alt):
    """Lo que hace la app con "compartir la ubicación": Position a su propio nodo."""
    p = mesh_pb2.Position(latitude_i=int(lat * 1e7), longitude_i=int(lon * 1e7), altitude=alt,
                          time=int(time.time()))
    iface.sendData(p.SerializeToString(), NUM_A, portNum=portnums_pb2.PortNum.POSITION_APP)


def main():
    d = tempfile.mkdtemp(prefix="pos-", dir="/tmp")
    esc = os.path.join(d, "esc.json")
    json.dump({"modelo": {"exponente": 3.0, "sombra_db": 0},
               "nodos": [{"nombre": "a", "x": 0, "y": 0, "nombre_largo": "Nodo A", "corto": "A"},
                         {"nombre": "b", "x": 1000, "y": 0, "nombre_largo": "Nodo B", "corto": "B"},
                         {"nombre": "c", "x": 0, "y": 1000, "nombre_largo": "Repetidor", "corto": "REP",
                          "args": ["-L", "39.4,-4.4,900"]}]}, open(esc, "w"))
    aire = subprocess.Popen([sys.executable, "-I", os.path.join(RAIZ, "simulador", "aire.py"), esc, "--lanzar",
                             "--dir", d, "--puerto", str(PUERTO), "--semilla", "5", "--duracion", "240"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    fallo = None
    iface = None
    try:
        b = AppJson(os.path.join(d, "b.sock"))
        time.sleep(3)

        # 1. repetidor con -L: reparte su posición fija al arrancar, aproximada (canal con clave pública)
        p = esperar(lambda: b.posiciones("!a1000003"), 30, "posición del repetidor")[0]
        assert abs(p["lat"] - 39.4) <= PASO_13 / 2 and abs(p["lon"] + 4.4) <= PASO_13 / 2, p
        assert p["lat"] != 39.4, "en el canal público no debe ir exacta: %s" % p
        print("1 OK: nodod -L reparte la posición fija, aproximada en el canal público (%.4f, %.4f)" % (p["lat"], p["lon"]))

        # 2. el GPS del móvil: la app lo manda a su nodo y el nodo lo reparte
        iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API_A)
        gps_del_movil(iface, 39.2, -4.1, 700)
        p = esperar(lambda: b.posiciones("!a1000001"), 30, "B recibe la posición de A")[0]
        assert abs(p["lat"] - 39.2) <= PASO_13 / 2 and abs(p["lon"] + 4.1) <= PASO_13 / 2, p
        print("2 OK: el GPS que comparte la app sale por radio como posición del nodo")

        # 3. otra lectura del GPS al momento: no se reparte otra vez (cada 15 min, como Meshtastic)
        gps_del_movil(iface, 39.25, -4.15, 700)
        time.sleep(8)
        assert len(b.posiciones("!a1000001")) == 1, b.posiciones("!a1000001")
        print("3 OK: las lecturas seguidas del GPS no gastan aire")

        # 4. canal 0 con posición exacta (precisión 32) y posición fija desde la app: sale enseguida y exacta
        ch = channel_pb2.Channel(index=0, role=channel_pb2.Channel.Role.PRIMARY, settings=channel_pb2.ChannelSettings(
            psk=b"\x01", module_settings=channel_pb2.ModuleSettings(position_precision=32)))
        iface.localNode._sendAdmin(admin_pb2.AdminMessage(set_channel=ch))
        time.sleep(1)
        iface.localNode.setFixedPosition(39.3456789, -4.2345678, 812)
        p = esperar(lambda: [x for x in b.posiciones("!a1000001") if abs(x["lat"] - 39.3456789) < 1e-6], 30,
                    "B recibe la posición fija exacta")[0]
        assert abs(p["lon"] + 4.2345678) < 1e-6, p
        print("4 OK: posición fija desde la app, exacta con precisión 32 en el canal")

        # 5. con posición fija, el GPS del móvil no cuenta; se ve en la configuración y en el propio nodo
        gps_del_movil(iface, 38.0, -3.0, 500)
        time.sleep(1)
        iface.close()
        iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API_A)
        assert iface.localNode.localConfig.position.fixed_position, iface.localNode.localConfig.position
        yo = iface.nodesByNum[NUM_A].get("position", {})
        assert abs(yo.get("latitude", 0) - 39.3456789) < 1e-6, yo
        assert iface.localNode.channels[0].settings.module_settings.position_precision == 32
        print("5 OK: la fija manda sobre el GPS del móvil; la app ve fixed_position y la posición del nodo")

        # 6. se quita la fija: vuelve a valer el GPS del móvil
        iface.localNode.removeFixedPosition()
        time.sleep(1)
        gps_del_movil(iface, 38.5, -3.5, 500)
        time.sleep(1)
        iface.close()
        iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API_A)
        assert not iface.localNode.localConfig.position.fixed_position
        yo = iface.nodesByNum[NUM_A].get("position", {})
        assert abs(yo.get("latitude", 0) - 38.5) < 1e-6, yo
        esperar(lambda: [x for x in b.posiciones("!a1000001") if abs(x["lat"] - 38.5) < 1e-6], 30,
                "B recibe otra vez el GPS del móvil")
        print("6 OK: sin la fija vuelve a repartirse el GPS del móvil")
    except AssertionError as ex:
        fallo = ex
    finally:
        if iface:
            iface.close()
        aire.send_signal(signal.SIGINT)
        salida, _ = aire.communicate(timeout=20)
    if fallo:
        print("FALLO:", fallo)
        print(salida[-3000:])
        for n in "ac":
            print("--- %s.log" % n)
            print(open(os.path.join(d, n + ".log")).read()[-2000:])
        sys.exit(1)
    print("OK: posición del nodo (fija o la del host)")


if __name__ == "__main__":
    main()
