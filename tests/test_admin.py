#!/usr/bin/env python3
"""Configurar el nodo desde la app: la librería oficial de Python de Meshtastic manda AdminMessage a un nodod del
aire virtual (cambiar nombre, radio, rol y canales; leerlos con get_*), y lo cambiado se guarda (-S) y se recupera al
volver a arrancar. GPL-3.0-or-later.

    pip install meshtastic           (en un entorno virtual)
    python tests/test_admin.py       (desde la raíz del repo, después de make; ~40 s)
"""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time

try:
    import meshtastic.tcp_interface
    from meshtastic.protobuf import admin_pb2, channel_pb2, config_pb2
except ImportError:
    print("SALTADA: falta la librería meshtastic (pip install meshtastic)")
    sys.exit(0)

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.join(AQUI, "..")
PUERTO = 4990
API = PUERTO + 200
CLAVE_CANAL = bytes(range(1, 17))


def esperar(cond, segundos, desc):
    t0 = time.time()
    while time.time() - t0 < segundos:
        r = cond()
        if r:
            return r
        time.sleep(0.2)
    raise AssertionError("no pasó en %d s: %s" % (segundos, desc))


def arrancar(d, cfg):
    esc = os.path.join(d, "esc.json")
    json.dump({"modelo": {"exponente": 3.0, "sombra_db": 0},
               "nodos": [{"nombre": "a", "x": 0, "y": 0, "nombre_largo": "Nodo A", "corto": "A",
                          "args": ["-S", cfg]}]}, open(esc, "w"))
    aire = subprocess.Popen([sys.executable, "-I", os.path.join(RAIZ, "simulador", "aire.py"), esc, "--lanzar",
                             "--dir", d, "--puerto", str(PUERTO), "--semilla", "5", "--duracion", "120"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    time.sleep(3)
    return aire


def conectar():
    for _ in range(20):
        try:
            return meshtastic.tcp_interface.TCPInterface(hostname="127.0.0.1", portNumber=API)
        except OSError:
            time.sleep(0.5)
    raise AssertionError("no se puede conectar a la API")


def admin(iface, msg):
    """Manda un AdminMessage al propio nodo y devuelve la respuesta (paquete decodificado)."""
    resp = []
    iface.localNode._sendAdmin(msg, wantResponse=True, onResponse=resp.append)
    return esperar(lambda: resp, 10, "respuesta a %s" % msg.WhichOneof("payload_variant"))[0]


def parar(aire):
    aire.send_signal(signal.SIGINT)
    salida, _ = aire.communicate(timeout=20)
    return salida


def main():
    d = tempfile.mkdtemp(prefix="adm-", dir="/tmp")
    cfg = os.path.join(d, "conf", "a.cfg")
    log_a = os.path.join(d, "a.log")
    fallo = None
    iface = None
    aire = arrancar(d, cfg)
    try:
        iface = conectar()
        assert iface.getLongName() == "Nodo A"
        assert not os.path.exists(cfg), "no se guarda nada mientras no se cambie"

        # 1. nombre
        iface.localNode.setOwner(long_name="Puesto 7", short_name="P7")
        esperar(lambda: os.path.exists(cfg), 5, "se guarda la configuración")
        m = admin(iface, admin_pb2.AdminMessage(get_owner_request=True))
        u = m["decoded"]["admin"]["getOwnerResponse"]
        assert u["longName"] == "Puesto 7" and u["shortName"] == "P7", u
        print("1 OK: set_owner aplicado, guardado y leído con get_owner")

        # 2. radio y rol, dentro de una transacción (se guarda una sola vez, al confirmar)
        guardados = open(log_a).read().count("configuración guardada")
        n = iface.localNode
        n.beginSettingsTransaction()
        n.localConfig.lora.modem_preset = config_pb2.Config.LoRaConfig.ModemPreset.MEDIUM_FAST
        n.localConfig.lora.hop_limit = 5
        n.writeConfig("lora")
        n.localConfig.device.role = config_pb2.Config.DeviceConfig.Role.ROUTER
        n.writeConfig("device")
        time.sleep(1)
        assert open(log_a).read().count("configuración guardada") == guardados, "guardado antes de confirmar"
        n.commitSettingsTransaction()
        esperar(lambda: open(log_a).read().count("configuración guardada") == guardados + 1, 5,
                "un solo guardado al confirmar")
        m = admin(iface, admin_pb2.AdminMessage(get_config_request=admin_pb2.AdminMessage.ConfigType.LORA_CONFIG))
        lora = m["decoded"]["admin"]["getConfigResponse"]["lora"]
        assert lora["modemPreset"] == "MEDIUM_FAST" and lora["hopLimit"] == 5, lora
        print("2 OK: LoRa y rol aplicados en una transacción, guardados una vez")

        # 3. canal secundario
        ch = channel_pb2.Channel(index=1, role=channel_pb2.Channel.Role.SECONDARY,
                                 settings=channel_pb2.ChannelSettings(name="caza", psk=CLAVE_CANAL))
        # (un ACK sin error no se lo da la librería a onResponse: se comprueba leyendo el canal)
        iface.localNode._sendAdmin(admin_pb2.AdminMessage(set_channel=ch), wantResponse=True)
        time.sleep(1)
        m = admin(iface, admin_pb2.AdminMessage(get_channel_request=2))
        c = m["decoded"]["admin"]["getChannelResponse"]
        assert c["index"] == 1 and c["settings"]["name"] == "caza" and c["role"] == "SECONDARY", c
        print("3 OK: canal secundario creado y leído con get_channel")

        # 4. lo que no se admite se rechaza sin tocar nada
        mala = config_pb2.Config(lora=config_pb2.Config.LoRaConfig(
            use_preset=True, region=config_pb2.Config.LoRaConfig.RegionCode.US, hop_limit=3))
        m = admin(iface, admin_pb2.AdminMessage(set_config=mala))
        assert m["decoded"]["routing"]["errorReason"] == "BAD_REQUEST", m
        malo = channel_pb2.Channel(index=0, role=channel_pb2.Channel.Role.DISABLED)
        m = admin(iface, admin_pb2.AdminMessage(set_channel=malo))
        assert m["decoded"]["routing"]["errorReason"] == "BAD_REQUEST", m
        m = admin(iface, admin_pb2.AdminMessage(get_config_request=admin_pb2.AdminMessage.ConfigType.LORA_CONFIG))
        assert m["decoded"]["admin"]["getConfigResponse"]["lora"]["region"] == "EU_868", m
        print("4 OK: región fuera de Europa y canal principal desactivado se rechazan (BAD_REQUEST)")

        # 5. metadatos con session_passkey
        m = admin(iface, admin_pb2.AdminMessage(get_device_metadata_request=True))
        a = m["decoded"]["admin"]
        assert a["getDeviceMetadataResponse"]["firmwareVersion"].endswith(".nodo") and a.get("sessionPasskey"), a
        print("5 OK: get_device_metadata con session_passkey")

        # 6. al volver a arrancar se recupera todo
        iface.close()
        iface = None
        parar(aire)
        aire = arrancar(d, cfg)
        iface = conectar()
        n = iface.localNode
        assert iface.getLongName() == "Puesto 7" and iface.getShortName() == "P7", iface.getLongName()
        assert n.localConfig.lora.modem_preset == config_pb2.Config.LoRaConfig.ModemPreset.MEDIUM_FAST, n.localConfig
        assert n.localConfig.lora.hop_limit == 5, n.localConfig.lora
        assert n.localConfig.device.role == config_pb2.Config.DeviceConfig.Role.ROUTER, n.localConfig.device
        assert n.channels[1].settings.name == "caza" and n.channels[1].settings.psk == CLAVE_CANAL, n.channels[1]
        print("6 OK: al volver a arrancar, nombre, radio, rol y canales son los guardados")
    except AssertionError as ex:
        fallo = ex
    finally:
        if iface:
            iface.close()
        salida = parar(aire)
    if fallo:
        print("FALLO:", fallo)
        print(salida[-3000:])
        print(open(log_a).read()[-3000:])
        sys.exit(1)
    print("OK: el nodo se configura desde la app y lo guarda")


if __name__ == "__main__":
    main()
