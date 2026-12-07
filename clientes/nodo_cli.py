#!/usr/bin/env python3
"""App de consola para el servicio nodod (ejemplo de cómo se conecta una app). GPL-3.0-or-later.

    nodo_cli.py escuchar              muestra lo que llega (textos, nodos, posiciones)
    nodo_cli.py escuchar --todo       también cada paquete oído, aunque no se pueda descifrar
    nodo_cli.py enviar "hola"         texto al canal 0, a todos
    nodo_cli.py enviar "hola" --a !c4aabbcc
    nodo_cli.py nodos | info | estado

Cualquier número de apps puede estar conectada a la vez: el servicio es el único que habla con el módem.
"""
import argparse
import json
import os
import socket
import sys


def ruta_socket():
    rt = os.environ.get("XDG_RUNTIME_DIR")
    return os.path.join(rt, "nodo.sock") if rt else "/tmp/nodo-%d.sock" % os.getuid()


class Nodo:
    def __init__(self, ruta=None):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(ruta or ruta_socket())
        self.f = self.s.makefile("r", encoding="utf-8")
        self.n = 0

    def pedir(self, cmd, **kw):
        """Manda una orden y devuelve su respuesta (los eventos que lleguen mientras se descartan)."""
        self.n += 1
        req = "r%d" % self.n
        self.s.sendall((json.dumps(dict(cmd=cmd, req=req, **kw), ensure_ascii=False) + "\n").encode())
        for linea in self.f:
            m = json.loads(linea)
            if m.get("req") == req:
                return m

    def eventos(self):
        for linea in self.f:
            yield json.loads(linea)


def mostrar(e):
    t = e.get("event")
    if t == "text":
        print("[%s -> %s] %s   (SNR %.1f, %s saltos)" % (e["from"], e["to"], e["text"], e["snr"],
                                                       e["hop_start"] - e["hop_limit"]))
    elif t == "nodeinfo":
        print("nodo %s: %s (%s)" % (e["from"], e["long_name"], e["short_name"]))
    elif t == "position":
        print("posición %s: %s, %s" % (e["from"], e.get("lat"), e.get("lon")))
    elif t == "packet":
        print("paquete %s -> %s id %d canal %s" % (e["from"], e["to"], e["id"], e.get("channel")))
    else:
        print(json.dumps(e, ensure_ascii=False))
    sys.stdout.flush()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("orden", choices=["escuchar", "enviar", "nodos", "info", "estado"])
    ap.add_argument("texto", nargs="?")
    ap.add_argument("--a", default="^all", help="destino: ^all o !xxxxxxxx")
    ap.add_argument("--canal", type=int, default=0)
    ap.add_argument("--todo", action="store_true", help="escuchar: también los paquetes que no se descifran")
    ap.add_argument("--socket")
    a = ap.parse_args()
    n = Nodo(a.socket)
    if a.orden == "escuchar":
        if a.todo:
            n.pedir("subscribe", packets=True)
        for e in n.eventos():
            mostrar(e)
    elif a.orden == "enviar":
        if not a.texto:
            ap.error("falta el texto")
        r = n.pedir("send_text", text=a.texto, to=a.a, channel=a.canal)
        if not r.get("ok"):
            sys.exit("error: %s" % r.get("error"))
        for e in n.eventos():     # espera al resultado de la transmisión
            if e.get("event") == "tx_result" and e["id"] == r["id"]:
                print("enviado" if e["status"] == "sent" else "no enviado: %s" % e["status"])
                break
    elif a.orden == "estado":
        n.pedir("status")
        for e in n.eventos():
            if e.get("event") == "status":
                print(json.dumps(e, indent=2, ensure_ascii=False))
                break
    else:
        print(json.dumps(n.pedir("nodes" if a.orden == "nodos" else "info"), indent=2, ensure_ascii=False))


if __name__ == "__main__":
    main()
