# Mensajes de un toque (formato v1)

Avisos predefinidos que viajan como **un código y sus datos**, no como texto: el catálogo está en cada equipo y no se
transmite. Así llegan estructurados (icono en el mapa, en el puesto que toca, en cualquier idioma) y ocupan menos aire.

Código: `nucleo/include/toque.h`, `nucleo/src/toque.c`. API: orden `send_toque` y evento `toque` de
[SERVICIO.md](SERVICIO.md). Pruebas: `tests/test_toque.c` y `make test-toque`.

## Formato
Puerto de Meshtastic `PRIVATE_APP` (256).

| Byte | Contenido |
|---|---|
| 0 | `tipo << 4 \| versión del catálogo`: `0x11` (tipo 1 = mensaje de un toque, catálogo v1) |
| 1 | Código del mensaje |
| 2… | Datos del código como varints, en el orden de la tabla. Los últimos se pueden omitir; 0 = no se sabe |

- **Posición:** latitud y longitud en grados × 10⁵ (~1 m), zigzag + varint (unos 8 bytes).
- **"Recibido"** lleva el código al que contesta; el mensaje concreto va en `Data.reply_id`, el campo estándar de
  Meshtastic.
- **Compatibilidad entre versiones:** un catálogo nuevo sólo añade códigos y datos al final. Quien recibe un código
  desconocido lo muestra como "Mensaje nº X: actualiza la app"; un dato nuevo al final se ignora.
- **Respaldo de texto:** los avisos que tiene que leer todo el mundo (5, 8 y 24) van con confirmación (`want_ack`) y
  **además como texto** normal, para quien lleve la app oficial de Meshtastic (que no muestra `PRIVATE_APP`).

## Catálogo
| Código | Mensaje | Datos |
|---|---|---|
| 1 | Pieza abatida (Res abatida si es caza mayor) | puesto, especie, cantidad, sexo |
| 2 | Herida, hay que pistear | puesto, especie, sexo |
| 3 | Perro perdido | perro |
| 4 | Suelta / empieza | modalidad |
| 5 | **Fin: descargar y enfundar** (+ texto) | — |
| 6 | Dejo el puesto | puesto |
| 7 | Necesito ayuda (no urgente) | — |
| 8 | **EMERGENCIA: herido** (+ texto) | posición (obligatoria) |
| 9 | Recibido | código al que contesta |
| 10 | Agarre: hace falta rematar | puesto, especie, sexo |
| 11 | Ahí te va | puesto (al que va), especie, cantidad |
| 12 | Fallo | puesto, especie |
| 13 | Recogida de puestos | — |
| 14 | Atento | puesto |
| 15 | Perro herido | perro |
| 16 | Seguimos | — |
| 17 | Paramos a descansar | — |
| 18 | Esperadme | — |
| 19 | He llegado | — |
| 20 | Me doy la vuelta | — |
| 21 | En posición | sector |
| 22 | Sector revisado, sin resultados | sector |
| 23 | Indicio encontrado | sector, posición |
| 24 | **PERSONA LOCALIZADA** (+ texto) | posición |
| 25 | Necesitamos relevo | sector |
| 26 | Volvemos a base | sector |

Códigos 1–15: caza. 16–20: senderismo. 21–26: búsqueda y rescate (el número de "puesto" es el del sector).

**Especies:** 1 jabalí, 2 ciervo, 3 corzo, 4 gamo, 5 muflón, 6 rebeco, 7 cabra montés, 8 zorro, 9 liebre, 10 conejo,
11 perdiz, 12 codorniz, 13 torcaz, 14 zorzal, 15 pato, 16 otra; grupos (cuando no se dice la especie): 17 caza mayor,
18 menor de pelo, 19 menor de pluma, 20 predador; 21 tórtola, 22 urraca, 23 córvidos.
**Sexo:** 1 macho, 2 hembra, 3 cría. **Modalidad:** 1 montería o batida, 2 aguardo, 3 rececho, 4 en mano o al salto,
5 ojeo, 6 puesto de paloma.

## Ejemplo
```
→ {"cmd":"send_toque","codigo":1,"puesto":4,"especie":1,"cantidad":1,"req":"t1"}
← {"req":"t1","ok":true,"id":2864434398,"bytes":5}
```
Carga: `11 01 04 01 01` (5 bytes).

## Cuánto se ahorra
Medido en el aire virtual (`make test-toque`, LongFast): "Res abatida, jabalí (puesto 4)" como toque = 5 bytes de
carga, 26 B en el aire, **437 ms**; el mismo aviso como texto, 60 B, **682 ms** (36 % menos). No se ahorra más
porque la cabecera de Meshtastic (16 B) va siempre.
