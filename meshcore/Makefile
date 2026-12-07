# Núcleo y servicio compatibles con MeshCore (mcd), aparte de lo de Meshtastic. GPL-3.0-or-later.
# Ver ../docs/MESHCORE.md. Reutiliza sin cambiarlos ../comun y ../nucleo/src/cripto.c (SHA-256, HMAC, X25519).
#   make -C meshcore        compilar (build/mcd y las pruebas)
#   make -C meshcore test   pruebas sin hardware
#   make -C meshcore test-red  mcd con tres nodos en el aire virtual
#   make -C meshcore test-api  la API de Meshtastic de mcd con la librería oficial
CC ?= gcc
CFLAGS ?= -std=c99 -O2 -Wall -Wextra -pedantic
CPPFLAGS += -Inucleo -I../comun/src -I../nucleo/include -I../nucleo/src -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
CRIPTO = nucleo/mc_cripto.c nucleo/mc_aes128.c ../nucleo/src/cripto.c ../nucleo/src/aes256.c
BUILD = build

COMUN = ../comun/src/modem_proto.c
NUCLEO = nucleo/mc.c $(CRIPTO) $(COMUN)

MCD_SRC = servicio/mcd.c servicio/api_mc_mt.c $(NUCLEO) ../servicio/almacen.c ../nucleo/src/pb.c ../nucleo/src/toque.c

all: $(BUILD)/mcd $(BUILD)/test_mc_cripto $(BUILD)/test_mc

$(BUILD)/mcd: $(MCD_SRC) nucleo/mc.h nucleo/mc_cripto.h servicio/api_mc_mt.h | $(BUILD)
	$(CC) $(CPPFLAGS) -I../servicio $(CFLAGS) -o $@ $(filter %.c,$^) -lm

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/test_mc_cripto: tests/test_mc_cripto.c $(CRIPTO) nucleo/mc_cripto.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/test_mc: tests/test_mc.c $(NUCLEO) nucleo/mc.h nucleo/mc_cripto.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(filter %.c,$^) -lm

test: $(BUILD)/test_mc_cripto $(BUILD)/test_mc
	./$(BUILD)/test_mc_cripto
	./$(BUILD)/test_mc

clean:
	rm -rf $(BUILD)

# mcd de punta a punta por el aire virtual (~1,5 min; desde la raíz del repo)
test-red: $(BUILD)/mcd
	cd .. && python3 meshcore/tests/test_mcd.py

# mcd visto por la librería oficial de Meshtastic (PYTHON con meshtastic instalado)
PYTHON ?= python3
test-api: $(BUILD)/mcd
	cd .. && $(PYTHON) meshcore/tests/test_mcd_api.py

.PHONY: all test test-red test-api clean
