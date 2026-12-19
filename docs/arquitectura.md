---
tags: [action-man, ps5, arquitectura]
actualizado: 2026-12-18
---

# Arquitectura

Líneas referidas a v2.9.18 (`171c90c`).

## Piezas

```mermaid
flowchart LR
  UI["eboot.bin<br>interfaz SDL2"] -->|"HTTP 127.0.0.1:34279"| SVC["switchd.elf<br>servicio"]
  UI -->|"elfldr, puerto 9021"| SVC
  SVC --> WEB["5 sitios fuente"]
  SVC --> DATA["/data/switchstore"]
  SVC --> EGL["/data/eglantineps5"]
  UI --> UPD["updater.elf"]
```

La interfaz envía `switchd.elf` al cargador de ELF. Si ninguno responde, arranca el mismo servicio
dentro de la app; para eso necesita poder escribir en `/data`. El servidor de PC es independiente.

## `native/service/switchd.c`

| Línea | Sección |
|---|---|
| 40 | `SVC_VERSION` y constantes de las fuentes |
| 225 | Cliente HTTP (libcurl) |
| 617 | Catálogo: guardar (922), cargar (944), rastreo (1953) |
| 2178 | Biblioteca instalada |
| 2499 | Opciones de descarga de cada ficha; filtro de hosts en 2685 |
| 3294 | Verificador de enlaces (4 hilos) |
| 3555 | Descargas: ocultar fallidos (3656), ejecutar (5138), crear (5409) |
| 5129 | Reordenar `roms` y `updates` al arrancar |
| 5495 | Autoactualización |
| 6534 | Envío de diagnóstico |
| 6872 | API HTTP (`handle_api`, 6972) |
| 7589 | `switchd_main` |

## `native/src/main.c`

| Línea | Sección |
|---|---|
| 82 | Colores |
| 715 | Hilos de trabajo |
| 1135 | Mando |
| 1261 | Peticiones al servicio |
| 2742 | Pantalla de catálogo |
| 3144 | Ficha del juego |
| 3409 | Biblioteca |
| 3671 | Aviso de actualización |
| 3844 | Descargas |
| 4488 | `main` |

## Estado de cada juego

Última columna de `/data/switchstore/catalog.tsv` (formato `SS6`):

| Valor | Significado |
|---|---|
| 0 | Sin comprobar; visible |
| 1 | Descargable |
| 2 | Oculto |
| 3 | Comprobándose |

Un juego pasa a 2 si el enlace está muerto, si no tiene enlaces compatibles o si el archivo
descomprimido no contiene `.nsp/.xci/.nsz/.nup`. No hay opción en la app para revertirlo.

## Archivos en la consola

| Ruta | Contenido |
|---|---|
| `/data/homebrew/PPSA99422` | La app |
| `/data/switchstore/catalog.tsv` | Catálogo y estado |
| `/data/switchstore/posts`, `covers` | Cachés |
| `/data/switchstore/drive.txt` | Disco elegido para descargar |
| `/data/switchstore/keys.conf` | URLs opcionales del usuario en formato OdobGames (`prod.keys`, `title.keys`, `firmware`, `firmware_ver`; sin URLs incluidas) |
| `/data/switchstore/firmware.ver` | Versión del firmware instalado |
| `/mnt/usbN/.actionman`, `/mnt/extN/.actionman` | Descargas en curso en otros discos |
| `/data/switchstore/downloads` | Descargas en curso; se vacía al arrancar y tras cada extracción |
| `/data/switchstore/library.tsv`, `library-files.tsv` | Juegos instalados |
| `/data/switchstore/service.log` | Registro del servicio; rota a 2 MiB |
| `/data/eglantineps5/roms`, `updates` | Archivos para Eglantine |
| `/data/eglantineps5/keys`, `user/keys`, `firmware` | Claves (`prod.keys`, `title.keys`) y firmware (`.nca`) para Eglantine |
| `/data/eglantineps5/switchstore.log` | Registro de la app |

## API del servicio

Lectura: `/api/status`, `/api/categories`, `/api/catalog`, `/api/game/<id>`, `/api/cover/<id>`,
`/api/jobs`, `/api/job/<id>`, `/api/library`, `/api/keys`, `/api/firmware`, `/api/update/status`, `/api/diag/status`.

Acciones: `/api/download`, `/api/pause/<id>`, `/api/resume/<id>`, `/api/cancel/<id>`,
`/api/library/delete`, `/api/drives`, `/api/jobs/clear`, `/api/keys/fetch`, `/api/firmware/fetch`, `/api/update/check`, `/api/update/install`, `/api/diag/upload`, `/api/shutdown`.

## Problemas detectados leyendo el código

Son del original. En `mods` están resueltos el 2 y el 4; en `odob-ports` (`mods.10+`) también el 5.

1. **API abierta a la red local.** El registro dice `127.0.0.1`, pero `switchd_main` escucha en
   `INADDR_ANY` y no se ve autenticación. Otro equipo de la red podría borrar archivos de la biblioteca.
2. **Diagnóstico sin opción de apagado.** Envía registros e ID de instalación a ntfy.sh al arrancar,
   en errores y cada 6 h. El nombre del canal está en el código público.
3. **Fallo de extracción = ficha oculta**, sin avisar ni poder deshacerlo.
4. **La autoactualización sustituye cualquier versión modificada** por la oficial.
5. **`.nsz` sin convertir.** Resuelto en `odob-ports` (`mods.10+`) con el conversor `native/service/nsz.c` (GPL-3.0, portado de OdobGames).
