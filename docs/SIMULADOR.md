# Aire virtual (`simulador/aire.py`)

Prueba redes enteras sin placas: cada nodo del escenario es un **módem virtual** que habla el mismo protocolo que el
firmware ([PROTOCOLO_MODEM.md](PROTOCOLO_MODEM.md)) por TCP, y a cada uno se le conecta un `nodod` de verdad (`-d tcp://127.0.0.1:puerto`).
El servicio y el núcleo no saben que no hay radio.

```bash
make
python3 simulador/aire.py simulador/escenarios/batida.json --lanzar          # hasta Ctrl-C
python3 clientes/nodo_cli.py escuchar --socket /tmp/aire-$(id -u)/base.sock  # una app en cualquier nodo
python3 clientes/nodo_cli.py enviar "hola" --socket /tmp/aire-$(id -u)/p3.sock
make test-red                                                                # prueba automática A - B - C
```
Opciones: `--duracion s`, `--semilla n` (repetible), `--registro f.jsonl` (cada suceso), `--puerto 4600`,
`--nodod-arg=-p --nodod-arg=shortfast` (otro preset para todos). Al empezar imprime la tabla de quién oye a quién.

## Qué simula
- **Propagación:** pérdida log-distancia (`exponente`: 2 espacio libre, 3–3,5 monte a ras de suelo) + **sombra**
  aleatoria por paquete (`sombra_db`) + pérdidas extra o enlaces **cortados** (`enlaces`) para cerros y edificios.
- **Recepción:** ruido térmico según el ancho de banda (+ `figura_ruido_db`); por debajo de la SNR mínima del SF el
  paquete no llega.
- **Tiempo real en el aire**, **semidúplex** (quien transmite no oye) y **colisiones**: sobrevive el paquete que es
  `captura_db` (6 dB) más fuerte que la suma de los demás; si no, se pierden.
- **Lo mismo que el firmware:** sub-banda y potencia (con la tabla de `comun/src/banda_eu.h`), duty cycle por hora,
  cola de 8, ventana de contienda, CAD antes de transmitir y abandono a los 30 s de canal ocupado.

## Qué NO simula (y hay que probar con radio)
- La **compatibilidad con Meshtastic**: el aire sólo ve nuestros nodos.
- La interferencia entre SF distintos, el error de frecuencia, el terreno real, la batería.
- El tiempo va a velocidad real: LongFast tarda lo que tardaría de verdad.

## Escenario
```json
{
  "modelo": {"exponente": 3.4, "sombra_db": 4, "captura_db": 6, "figura_ruido_db": 6, "ganancia_antena_dbi": 3},
  "nodos": [
    {"nombre": "base", "x": 0, "y": 0, "nombre_largo": "Base pueblo", "corto": "BASE"},
    {"nombre": "cerro", "lat": 40.41, "lon": -3.70, "rol": "router", "num": "!a2000001", "args": ["-H", "4"]}
  ],
  "enlaces": [{"a": "base", "b": "p2", "cortado": true}, {"a": "base", "b": "p1", "extra_db": 25}]
}
```
Posiciones en metros (`x`, `y`) o en coordenadas (`lat`, `lon`). `rol`: client, client_mute o router.

## Lo que ya ha enseñado (02-12-2026)
- **Nodo oculto:** en `linea.json`, A y C no se oyen, transmiten a la vez y sus paquetes chocan en B. El CAD no lo
  puede evitar porque ninguno oye al otro.
- **Arranque a la vez:** en `batida.json` los 8 nodos se presentan en el mismo segundo: 38 colisiones en un minuto y
  el repetidor perdió 12 paquetes. La base sólo aprendió 4 de los 7 nodos. Idea: que la presentación inicial espere un
  tiempo aleatorio de varios segundos (Meshtastic la retrasa algo, ver su código).
