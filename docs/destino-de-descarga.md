---
tags: [action-man, ps5, diseno]
actualizado: 2026-12-18
estado: programado, probado en consola con USB; falta el M.2
---

# Elegir dónde descargar

## Qué lee EglantinePS5 (v1.000.004)

| Sitio | Juegos | Actualizaciones y DLC |
|---|---|---|
| Carpeta elegida en Settings > Game files (por defecto `/data/eglantineps5`) | `roms/` | `updates/` |
| USB `/mnt/usb0` a `/mnt/usb7` | `games/`, automático | No |
| M.2 `/mnt/ext1` | Solo si es la carpeta elegida | Solo si es la carpeta elegida |

Solo se elige una carpeta, y ahí deben estar también `keys/` y `firmware/`.
Fuente: `headless/eglantineps5/eden_services.cpp:1003` y README de heydemoura/EglantinePS5.

## Discos de la consola (2026-12-18)

| Disco | Ruta | Libre | Total |
|---|---|---|---|
| Interno | `/data` | 15 GB | 675 GB |
| M.2 | `/mnt/ext1` | 36 GB | 512 GB |
| USB exFAT | `/mnt/usb0` | 432 GB | 500 GB |

## Código

- `native/service/drives.h`: discos, rutas, detección y espacio.
- `native/service/nca.h`: número y nombre del juego leídos dentro del archivo.
- `switchd.c`: `GET`/`POST /api/drives`, campo `drive` en `/api/download`, biblioteca con todos los discos.
- `main.c`: `draw_drives` y `handle_drives_input`. Se abre al descargar y con Triángulo en Library.
- La elección general se guarda en `/data/switchstore/drive.txt`. Sin ella, se usa la consola.
- Prueba en el PC: `native/tools/test-drives.sh` (84 comprobaciones).
- No es un cambio personal: se puede proponer en un PR.

## Cómo se elige la carpeta

`rom_path_classify` (`extract.c`) mira cada archivo en este orden y se queda con la primera señal clara:

1. Carpeta dentro del comprimido: `Update`, `Patch`, `DLC` o `Base`.
2. Esas mismas palabras, sueltas, en el nombre del archivo.
3. `.nup`: juego.
4. Versión distinta de 0, o número de título que no termina en `000`: actualización o DLC.
5. Número terminado en `000`: juego. Si la única pista es `[v0]`: juego, salvo que el botón diga DLC.
6. Sin señales: el tipo del botón de descarga elegido.

Los juegos van al disco elegido; las actualizaciones y los DLC, a `/data/eglantineps5/updates`.

## Si ya lo tienes

Al descargar, `GET /api/drives?wp=<ficha>&kind=<tipo>&id=<número>&title=<nombre>` busca en todos los discos
(`lib_matches`), también lo copiado por FTP. `existing` trae, en este orden:

1. Lo que la app guardó para esa ficha, y lo que tenga el número de título del enlace o del nombre de la descarga.
2. Si no hay nada: lo que tenga el mismo nombre (`byName`). Solo avisa; nunca se borra. Los DLC no se buscan por nombre.

`canReplace` dice si alguno se puede reemplazar. La ventana los muestra y ofrece:

| Botón | Qué hace |
|---|---|
| X, "Download and replace" | Borra el viejo al empezar a recibir el nuevo (`replace: true` en `/api/download`) |
| Cuadrado, "Keep both" | Descarga y deja los dos |
| X, "Download anyway" | Sale si no se puede confirmar el número de título. No borra nada |

Las actualizaciones y los DLC solo abren la ventana si ya hay uno; si no, empiezan directo.

El viejo se borra **primero**, para usar su espacio. `dl_replace_first` (`switchd.c`) lo hace cuando llegan los
primeros datos del nuevo y parecen un juego o un comprimido. No borra nada si:

- el enlace falla o responde una página web;
- el nuevo no cabría ni borrando el viejo;
- el archivo no tiene número de título, o no es de esa ficha ni tiene el mismo número que la descarga;
- es otro DLC, o se sabe que es una versión más nueva que la descargada;
- el disco del viejo está desconectado.

Si es un comprimido, aún no se sabe qué trae: borra el viejo de esa ficha y tipo solo si es un único título, y nunca un DLC.
Lo que no se pudo decidir al empezar lo revisa `lib_replace_old` al terminar, por número de título.

Si la descarga falla después de borrar, se pierde el viejo; el error empieza con `the old file was deleted`.

## Cómo se reconoce un archivo

`nca_identify` (`native/service/nca.h`) lee el número de título y el nombre dentro del `.nsp`, `.nsz` o `.xci`, sin EglantinePS5:

1. Abre la lista de archivos del paquete, que no está cifrada.
2. Descifra solo las partes pequeñas: `.cnmt.nca` trae el número y el NCA de control trae el nombre (`control.nacp`).
   Usa `/data/eglantineps5/keys/prod.keys`; las llaves no se copian, no se envían ni salen en los registros.
3. Sin `prod.keys`, el número sale del nombre del ticket (`010086d01c1de0000000000000000010.tik`), si lo hay.
4. Si nada de eso sirve, se usa el número escrito en el nombre del archivo.

`file_identify` (`switchd.c`) guarda el resultado en memoria: cada archivo se lee una vez, y otra si cambia el archivo o `prod.keys`.
El formato se comprobó con el código de EglantinePS5 (GPL-3.0): `fssystem_nca_header.h`, `partition_filesystem.h` y `control_metadata.cpp`.

Si el nombre no se puede leer, `game_title` usa el que EglantinePS5 haya guardado en `/data/eglantineps5/covers/<hash>.name`
(`eden_services.cpp:171` y `:213`). `title_plain` quita mayúsculas, acentos, corchetes, versión y palabras como `Switch NSP`.

Un DLC no trae nombre propio: muestra el de su juego, si está en algún disco.

## Qué muestra Library

`egl_extras` (`main.c`) lo saca del número de título (`titleId` de `/api/library`) y de la versión `[vN]` o `[N]` del nombre, sin internet:

| Marca | Significado |
|---|---|
| `Update v65536 + 1 DLC` | Lo que hay en disco para ese juego |
| `2 updates` | Actualizaciones repetidas |
| `Older update` | Hay otra más nueva en disco |
| `Game not found` | Actualización o DLC sin su juego |

Si el archivo se llama, por ejemplo, `file1.nsp`, la lista muestra `Nombre real  —  file1.nsp`. `lib_titles` (`switchd.c`)
busca el nombre en este orden: el de dentro del archivo, el de la ficha de la que se descargó, el texto antes del número en el
nombre del archivo y, por último, el de otro archivo del mismo juego. Sin ninguno, queda el nombre del archivo.

## Downloads

- Muestra el disco mientras descarga. R1 limpia la lista (`POST /api/jobs/clear`) sin borrar archivos.
- Pedir un enlace que ya se está descargando lleva a esa misma descarga.
- X se ignora 500 ms al aparecer la lista de discos, para que un doble toque no elija uno.

## Diseño

- **General:** opción "Descargar en" con los discos conectados y su espacio libre. Se guarda.
- **Por juego:** al pulsar descargar sale la lista con el disco general ya marcado.
- **Carpetas:** consola `/data/eglantineps5/roms`; USB `/mnt/usbN/games`; M.2 `/mnt/ext1/eglantineps5/roms`
  con aviso de que EglantinePS5 no lo verá si no es su carpeta elegida.
- **Actualizaciones y DLC:** siempre a `/data/eglantineps5/updates`.
- **Temporales:** en una carpeta propia del mismo disco, para no llenar el interno al descomprimir.
- **Disco desconectado:** avisar y pedir otro. Nunca cambiar de disco en silencio.

## Cuidado al programarlo

- `sweep_archive_files` borra los `.rar/.zip/.7z` de la carpeta que recibe y `migrate_walk` mueve archivos.
  **Nunca** ejecutarlos en un USB o M.2: ahí hay archivos del usuario. Limpiar solo la carpeta temporal propia.
- Las carpetas `/mnt/usbN` y `/mnt/extN` existen aunque no haya disco. Comparar `st_dev` con `/mnt` y `/data`.
- `statvfs()` cierra la app cuando el servicio corre dentro de `eboot.bin` (`switchd.c:658`).
- El destino se fija al crear la descarga (`job_t.dst`).
- Los números de descarga se repiten al reiniciar: se borra el `.part` anterior antes de empezar.
- Descargar un archivo con el mismo nombre que uno de `games/` lo reemplaza, igual que en la consola.
- Un comprimido necesita el doble de su tamaño; se comprueba al empezar. FAT32 no admite archivos de más de 4 GB.
- La biblioteca debe recordar el disco y no dar por borrado un juego si el disco está desconectado.
- Sin comprobar: que el servicio pueda escribir en `/mnt/usb0` y `/mnt/ext1`.

## Cómo lo hacen otros

| Homebrew | Qué aporta | Dónde |
|---|---|---|
| FileDen (GPL-3.0) | Lista de discos, nombres y detección por `st_dev` | `fsops.c:394` |
| ProsperoStore (GPL-3.0) | De qué disco es una ruta | `src/system/locations.cpp:150` |
| RecompStore (GPL-3.0) | Espacio por disco y nombres "USB n" | `app/src/store_engine.cpp:2088` |
| EglantinePS5 (GPL-3.0) | Qué carpetas lee | `headless/eglantineps5/eden_services.cpp:1003` |

Para buscar más ejemplos: skill `ps5-ref`.
