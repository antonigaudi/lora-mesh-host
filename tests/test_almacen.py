#!/usr/bin/env python3
"""Almacén de nodod (-D) en el aire virtual. GPL-3.0-or-later.

    python tests/test_almacen.py      (desde la raíz del repo, después de make; ~2 min, LongFast en tiempo real)

A es un nodo "refugio" con almacén; B es un nodo normal. Se comprueba:
  1. lo que llega a A sin ninguna app conectada se le entrega a la app de Meshtastic al conectarse (y sólo una vez);
  2. la orden history, y que el historial sobrevive a un reinicio de A;
  3. un directo de A a B con B apagado queda pendiente; al volver B se reintenta solo y la app que lo mandó recibe
     la confirmación de B con el id original;
  4. nada de lo guardado se vuelve a difundir por la radio.
Con la librería meshtastic se prueba además la entrega a la app oficial; sin ella, sólo lo de JSON.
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
NODOD = os.path.join(RAIZ, "build", "nodod")
PUERTO = 4970
API_A = PUERTO + 200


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

    def orden(self, **kw):
        self.s.sendall((json.dumps(kw) + "\n").encode())

    def pedir(self, **kw):
        kw["req"] = "r%f" % time.time()
        self.orden(**kw)
        return esperar(lambda: self.buscar(lambda e: e.get("req") == kw["req"]), 10, kw["cmd"])[0]

    def buscar(self, cond):
        with self.lock:
            return [e for e in self.eventos if cond(e)]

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


def lanzar(d, nombre, puerto, extra):
    log = open(os.path.join(d, nombre + "2.log"), "a")
    return subprocess.Popen([NODOD, "-d", "tcp://127.0.0.1:%d" % puerto, "-s", os.path.join(d, nombre + ".sock"),
                             "-n", "Nodo " + nombre.upper(), "-c", nombre.upper(), "-K",
                             os.path.join(d, nombre + ".clave"), "-T", "off"] + extra, stdout=log, stderr=log)


def parar(nombre, d):
    sock = os.path.join(d, nombre + ".sock")
    # el nodod puede haberlo lanzado aire.py: se busca por su socket, sea cual sea la orden que lo arrancó
    r = subprocess.run(["pgrep", "-f", "--", "-s " + sock + "( |$)"], capture_output=True, text=True)
    pids = [int(p) for p in r.stdout.split()
            if os.path.basename(open("/proc/%s/cmdline" % p, "rb").read().split(b"\0")[0]) == b"nodod"]
    assert pids, "no encuentro el nodod de " + nombre
    for pid in pids:
        os.kill(pid, signal.SIGTERM)
    for _ in range(50):
        if not any(os.path.exists("/proc/%d" % p) and "zombie" not in open("/proc/%d/status" % p).read()
                   for p in pids):
            break
        time.sleep(0.1)
    time.sleep(0.3)


def main():
    d = tempfile.mkdtemp(prefix="alm-", dir="/tmp")
    alm = os.path.join(d, "almacen_a")
    esc = os.path.join(d, "esc.json")
    json.dump({"modelo": {"exponente": 3.0, "sombra_db": 0},
               "nodos": [{"nombre": "a", "x": 0, "y": 0, "nombre_largo": "Refugio A", "corto": "A",
                          "args": ["-D", alm]},
                         {"nombre": "b", "x": 1000, "y": 0, "nombre_largo": "Nodo B", "corto": "B"}]},
              open(esc, "w"))
    aire = subprocess.Popen([sys.executable, "-I", os.path.join(RAIZ, "simulador", "aire.py"), esc, "--lanzar",
                             "--dir", d, "--puerto", str(PUERTO), "--semilla", "7", "--duracion", "400"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    fallo = None
    extra = []
    try:
        a = AppJson(os.path.join(d, "a.sock"))
        b = AppJson(os.path.join(d, "b.sock"))
        esperar(lambda: a.pedir(cmd="info")["ready"] and b.pedir(cmd="info")["ready"], 20, "nodos listos")
        assert a.pedir(cmd="info")["store"] is True
        # que se conozcan (claves): NodeInfo de arranque
        esperar(lambda: any(n["node"] == "!a1000002" and "public_key" in n for n in a.pedir(cmd="nodes")["nodes"]),
                40, "A conoce la clave de B")
        esperar(lambda: any(n["node"] == "!a1000001" and "public_key" in n for n in b.pedir(cmd="nodes")["nodes"]),
                40, "B conoce la clave de A")

        # 1. B escribe a todos y un directo a A, sin app de Meshtastic en A
        b.orden(cmd="send_text", text="corzo hacia el collado")
        esperar(lambda: a.buscar(lambda e: e.get("event") == "text" and e["text"] == "corzo hacia el collado"), 30,
                "A recibe la difusión")
        time.sleep(4)
        b.orden(cmd="send_text", text="te espero en el refugio", to="!a1000001", want_ack=True)
        esperar(lambda: a.buscar(lambda e: e.get("event") == "text" and e["text"] == "te espero en el refugio"), 40,
                "A recibe el directo")
        h = a.pedir(cmd="history")["messages"]
        textos = [m.get("text") for m in h]
        assert "corzo hacia el collado" in textos and "te espero en el refugio" in textos, h
        dm = [m for m in h if m.get("text") == "te espero en el refugio"][0]
        assert dm["pki"] is True and dm["dir"] == "rx", dm
        print("1 OK: historial con difusión y directo (PKI)")

        if meshtastic:
            recibidos = []

            def al_recibir(packet, interface):
                recibidos.append(packet)
            pub.subscribe(al_recibir, "meshtastic.receive.text")
            # la API de Meshtastic de A está en PUERTO + 200
            iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API_A)
            esperar(lambda: {"corzo hacia el collado", "te espero en el refugio"} <=
                    {p["decoded"].get("text") for p in recibidos}, 15, "la app recibe lo guardado al conectarse")
            p = [p for p in recibidos if p["decoded"].get("text") == "te espero en el refugio"][0]
            assert p.get("pkiEncrypted") and p["fromId"] == "!a1000002", p
            iface.close()
            time.sleep(1)
            recibidos.clear()
            iface = meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API_A)
            time.sleep(3)
            assert not recibidos, "se ha vuelto a entregar: %s" % recibidos
            iface.close()
            print("1b OK: la app de Meshtastic recibe lo que llegó sin ella, una sola vez")
        else:
            extra.append("1b SALTADA: falta la librería meshtastic")

        # 3. B se apaga; A le manda un directo -> pendiente
        b.cerrar()
        parar("b", d)
        a.eventos.clear()
        r = a.pedir(cmd="send_text", text="la batida empieza a las 9", to="!a1000002", want_ack=True)
        oid = r["id"]
        esperar(lambda: a.buscar(lambda e: e.get("event") == "ack" and e["id"] == oid and e["error"] == 5), 90,
                "el directo falla (MAX_RETRANSMIT)")
        ob = a.pedir(cmd="outbox")["outbox"]
        assert [o for o in ob if o["id"] == oid and not o["sending"]], ob
        print("3a OK: directo a un nodo apagado: falla y queda pendiente")
        # B vuelve (otro nodod, misma clave): su NodeInfo de arranque dispara el reintento
        tx_antes = len(a.buscar(lambda e: e.get("event") == "tx_result"))
        lanzar(d, "b", PUERTO + 1, [])
        b = AppJson(os.path.join(d, "b.sock"))
        esperar(lambda: b.buscar(lambda e: e.get("event") == "text" and e["text"] == "la batida empieza a las 9"), 90,
                "B recibe el directo reintentado")
        esperar(lambda: a.buscar(lambda e: e.get("event") == "ack" and e["id"] == oid and e["error"] == 0), 40,
                "A avisa de la entrega con el id original")
        assert not [o for o in a.pedir(cmd="outbox")["outbox"] if o["id"] == oid]
        print("3b OK: al volver B se reintenta solo, se confirma con el id original y sale de pendientes")

        # 4. nada se ha re-difundido: A sólo ha transmitido su NodeInfo, el directo, sus reintentos y ACK
        hist_tx = [m for m in a.pedir(cmd="history", limit=500)["messages"] if m["dir"] == "tx"]
        assert all(m.get("text") == "la batida empieza a las 9" for m in hist_tx), hist_tx
        txs = a.buscar(lambda e: e.get("event") == "tx_result")
        assert len(txs) - tx_antes <= 8, txs
        print("4 OK: lo guardado no se difunde por la radio")

        # 2. reinicio de A: el historial sigue
        a.cerrar()
        parar("a", d)
        lanzar(d, "a", PUERTO, ["-D", alm])
        a = AppJson(os.path.join(d, "a.sock"))
        h = a.pedir(cmd="history", peer="!a1000002")["messages"]
        textos = [m.get("text") for m in h]
        assert "te espero en el refugio" in textos and "la batida empieza a las 9" in textos, h
        print("2 OK: el historial sobrevive a un reinicio (y se filtra por nodo)")
    except AssertionError as ex:
        fallo = ex
    finally:
        aire.send_signal(signal.SIGINT)
        salida, _ = aire.communicate(timeout=20)
        for n in ("a", "b"):
            parar(n, d)
    for e in extra:
        print(e)
    if fallo:
        print("FALLO:", fallo)
        print(salida[-3000:])
        for f in sorted(os.listdir(d)):
            if f.endswith(".log"):
                print("----", f)
                print(open(os.path.join(d, f)).read()[-2500:])
        sys.exit(1)
    print("OK: almacén (historial, entrega a la app, directos pendientes)")


if __name__ == "__main__":
    main()
