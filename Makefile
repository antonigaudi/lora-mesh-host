# Un módem LoRa, varios protocolos en el host. GPL-3.0-or-later.
#   make            nodod (Meshtastic) + mcd (MeshCore) + pruebas
#   make test       pruebas sin hardware de los dos núcleos y de nodod
#   make test-meshcore-red  red de 3 mcd (MeshCore) con el aire virtual (~1,5 min)
#   make test-red   red de 3 nodod con el aire virtual (unos 20 s, LongFast en tiempo real)
#   make test-toque     mensajes de un toque por el aire virtual
#   make test-almacen   almacén de nodod (historial, entrega a la app, directos pendientes) en el aire virtual
#   make test-api   apps oficiales: librería de Python de Meshtastic contra nodod (PYTHON con meshtastic instalado)
#   make test-posicion  posición del nodo: GPS del host o fija (-L / desde la app) (PYTHON con meshtastic)
#   make test-admin configurar el nodo desde la app (AdminMessage) y guardarlo con -S (PYTHON con meshtastic)
#   make firmware   firmware del módem (Heltec V2.1; FW_ENV=heltec_v2_0 para la V2.0)
CC ?= gcc
CFLAGS ?= -std=c99 -O2 -Wall -Wextra -pedantic
CPPFLAGS += -Icomun/src -Inucleo/include -Inucleo/src -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
NUCLEO = nucleo/src/nucleo.c nucleo/src/api_mt.c nucleo/src/pb.c nucleo/src/aes128.c nucleo/src/aes256.c nucleo/src/cripto.c nucleo/src/toque.c nucleo/src/config.c comun/src/modem_proto.c
PIO ?= $(HOME)/.platformio/penv/bin/pio
FW_ENV ?= heltec_v2_1
BUILD = build
PYTHON ?= python3

all: $(BUILD)/nodod $(BUILD)/test_nucleo $(BUILD)/test_cripto $(BUILD)/test_pki $(BUILD)/test_toque meshcore

meshcore:
	$(MAKE) -C meshcore

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/test_nucleo: tests/test_nucleo.c $(NUCLEO) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/test_cripto: tests/test_cripto.c nucleo/src/cripto.c nucleo/src/aes256.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/test_toque: tests/test_toque.c nucleo/src/toque.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/test_pki: tests/test_pki.c $(NUCLEO) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -D_GNU_SOURCE -o $@ $^

$(BUILD)/nodod: servicio/nodod.c servicio/almacen.c servicio/almacen.h $(NUCLEO) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(filter %.c,$^)

test: $(BUILD)/test_nucleo $(BUILD)/test_cripto $(BUILD)/test_pki $(BUILD)/test_toque $(BUILD)/nodod
	./$(BUILD)/test_cripto
	./$(BUILD)/test_nucleo
	./$(BUILD)/test_pki
	./$(BUILD)/test_toque
	python3 -I tests/test_servicio.py
	$(MAKE) -C meshcore test

test-meshcore-red:
	$(MAKE) -C meshcore test-red

test-red: $(BUILD)/nodod
	python3 -I tests/test_aire.py

test-api: $(BUILD)/nodod
	$(PYTHON) tests/test_api_mt.py

test-posicion: $(BUILD)/nodod
	$(PYTHON) tests/test_posicion.py

test-admin: $(BUILD)/nodod
	$(PYTHON) tests/test_admin.py

test-almacen: $(BUILD)/nodod
	$(PYTHON) tests/test_almacen.py

test-toque: $(BUILD)/nodod
	$(PYTHON) tests/test_toque_red.py

firmware:
	cd firmware/modem && $(PIO) run -e $(FW_ENV)

clean:
	rm -rf $(BUILD)
	$(MAKE) -C meshcore clean

.PHONY: all meshcore test-meshcore-red test test-red test-api test-admin test-posicion test-almacen test-toque firmware clean
