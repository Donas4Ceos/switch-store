---
tags: [action-man, ps5, bitacora]
actualizado: 2026-12-18
---

# Bitácora

## 2026-12-18

- Comparados el original y el fork de OdobGames. Se trabaja sobre el original.
- Descarga fallida de las 15:55: el RAR no contenía ningún juego. La app borró el archivo y ocultó la
  ficha (`103082`). No se ha cambiado nada en la consola.
- Clonado v2.9.18, creada la rama `mods` y escrita esta documentación.
- Comprobada la sintaxis de los `.mjs` y de `web/app.js`.
- Descargado el SDK en `.deps/` y compilada la v2.9.18 sin cambios. Sin probar en consola.

- Apagados la autoactualización y el envío de registros; versión `2.9.18-mods`. Compila y los
  ejecutables ya no contienen las direcciones de ntfy ni de los releases. Sin probar en consola.
- El dueño decidió dejar como está el acceso al servicio desde la red local.
- Los cambios personales no van en un PR: ver `antes-de-un-pr.md`.
- Copiada `2.9.18-mods` a `/data/homebrew/PPSA99422` (`eboot.bin`, `switchd.elf`, `updater.elf`).
  Antes estaba el ZIP oficial exacto, guardado en `.deps/official/`. 
- Probada `2.9.18-mods`: arranca, reemplaza al servicio oficial, carga el catálogo, no envía registros
  ni consulta actualizaciones. Sin probar una descarga.
- Creada la skill `ps5-ref` y el diseño de `destino-de-descarga.md`.
- Programada la selección de disco. Pasa 30 comprobaciones en el PC y compila para PS5.
- Copiada `2.9.18-mods.2` a la consola. Descarga al USB probada: juego en `/mnt/usb0/games`, comprimido borrado, sin restos.
- `2.9.18-mods.3`, instalada; movió bien el DLC: los DLC con `[v0]` iban a `roms` (fallo del original); ahora el número del título decide.
  Al arrancar, mueve a `updates` los que quedaron mal. El mensaje final dice la carpeta real.
- `2.9.18-mods.4`, probada en la consola (descarga, borrado desde Library): Library muestra el disco de cada juego, actualización y DLC.
  Si la única pista del nombre es `[v0]` y el botón dice DLC, va a `updates`.
- Decidido: no cambiar la limpieza del original (al arrancar borra los comprimidos de `roms` y `updates` internas)
  ni el flujo de descargas interrumpidas.
- `2.9.18-mods.5`, incluida en la `mods.6`: textos mal codificados corregidos; doble toque de X ya no elige disco; un mismo enlace
  no se descarga dos veces a la vez; Downloads muestra el disco y limpia terminadas con R1; Library indica si cada
  juego tiene actualización o DLC, y avisa si falta el juego.
- `2.9.18-mods.6`, incluida en la `mods.7`: Library muestra la versión de la actualización y marca las repetidas.
- También en la `mods.6`: aviso al descargar algo que ya tienes, con "Download and replace" y "Keep both". Solo reemplaza
  archivos que bajó la app para esa ficha, con el mismo número de título y que no sean más nuevos.
- `2.9.18-mods.7`, probada en la consola (arranque y descarga al USB; el reemplazo no): al reemplazar, borra primero el viejo para usar su espacio, en cuanto llegan datos válidos del nuevo.
  También reconoce versiones escritas como `[196608]`.
- `2.9.18-mods.8`, copiada a la consola, sin abrir: reconoce juegos, actualizaciones y DLC leyendo el número de título dentro del archivo, aunque
  estén renombrados o copiados por FTP. Lo usan Library y el aviso de "ya lo tienes". Si solo coincide el nombre, avisa y no borra.
  Library muestra el nombre real junto al del archivo.
- `2.9.18-mods.9`, copiada a `/data/homebrew/PPSA99422` y arrancada en la consola (reemplazó al servicio `mods.8` sin errores; catálogo cargado con 12192 juegos): lee el nombre y el número dentro del `.nsp`, `.nsz` o `.xci` con el `prod.keys` de la consola, sin
  depender de EglantinePS5. Probado en el PC con archivos de ejemplo cifrados; falta comprobar un juego real en Library desde la consola.
- Creado el fork público `Donas4Ceos/switch-store` y abierto el **PR #4** (`pr/storage-and-library` → `DoctorXGR/switch-store#4`, en inglés) con las mejoras de almacenamiento y biblioteca de `mods.9` (sin cambios `NO-PR`; 84/84 pruebas en PC y probado en PS5).
- `2.9.18-mods.10` (rama `odob-ports` desde `mods`): portados de `OdobGames/switch-store` (GPL-3.0, `f492a8f`) el conversor automático `.nsz` → `.nsp` (`native/service/nsz.c`, sin `prod.keys`), el escritor asíncrono de 16 MB y la ruta rápida RAR5 Store (`extract.c`, manteniendo el enrutado de `updates/`), hasta 3 mirrors de respaldo automáticos por descarga (`switchd.c` + `main.c`) y abrir la ficha o buscar en la tienda desde Library con `L3` (`wpId` en `/api/library`). No se portaron `/api/keys/fetch` ni `/api/firmware/fetch` (claves/firmware propietarios de Nintendo). Copiada a `/data/homebrew/PPSA99422` y arrancada en la consola (reemplazó a `switchd 2.9.18` sin errores; catálogo cargado con 12200 juegos, sin diagnósticos ni autoactualización).
- `2.9.18-mods.11` (rama `odob-ports`): añadida la sección **Keys & Firmware** en Library y los endpoints `/api/keys`, `/api/keys/fetch`, `/api/firmware`, `/api/firmware/fetch` + `extract_firmware_archive` (sin ninguna URL incluida en el código). Refactorizado el módulo para usar las funciones originales de `OdobGames/switch-store` (`f492a8f`, GPL-3.0): `parse_prod_keys_file`, `parse_title_keys_file`, `load_keys_inventory`, `free_keys_inventory`, `copy_small_file`, `merge_title_keys_files`, `fetch_keys_file`, `fetch_keys_thread`, `keys_fetch_async`, `count_firmware_ncas`, `read_fw_version`, `fw_clean_dir`, `fetch_firmware_thread` y `firmware_fetch_async`, con variables de entrada vacías (`KEY_SRC_PROD`, `KEY_SRC_TITLE`, `KEY_SRC_ZIP`, `FW_SRC_URL`), soporte para `/data/switchstore/keys.conf` (formato original de OdobGames, incluyendo `keys.zip`) y parámetros JSON (`prodUrl`/`titleUrl`/`zipUrl`/`url`/`version`), sincronización con `EGL_USER_KEYS`, fusión de `title.keys`, protección anti-downgrade de `prod.keys` e instalación de firmware en directorio temporal (`.staging`). Añadida `extract_keys_archive` (`native/service/extract.c`) para buscar y extraer recursivamente `prod.keys` y `title.keys` desde archivos comprimidos (ZIP/7z/RAR/tar/gz/xz/zstd) ignorando `__MACOSX/` y dotfiles, tanto con `KEY_SRC_ZIP` / `keys.zip` / `zipUrl` como automáticamente si `KEY_SRC_PROD` o `KEY_SRC_TITLE` entregan un archivo comprimido. Añadida `json_extract_links_href` en `fetch_keys_file` para resolver respuestas JSON con `"links": [{"label": "DOWNLOAD", "href": "..."}]` (en la raíz o un nivel anidado). Eliminado el archivo `setup-urls.txt`. Pasa 110/110 pruebas en PC (`test-drives.sh`, ASAN/UBSAN) y compila sin warnings para PS5 (`eboot.bin`, `switchd.elf`, `updater.elf`). Sin desplegar.

- `2.9.19-mods.12` (rama `odob-ports`): mezclada la v2.9.19 del original (`d713ac2`). Toma el puerto antes de limpiar;
  la limpieza sigue siendo por disco y no toca la carpeta de juegos del USB. Compila y pasa 110/110 pruebas en el PC. Copiada a la consola: arranque, catálogo, discos y Library bien; faltan descargas.
- También en `2.9.19-mods.12` (`odob-ports`, sin URLs en Git): adaptado **Keys & Firmware** al manifiesto JSON combinado (`KEYS`/`FIRMWARE` en Base64 con detección dinámica de versión desde `first_row.text` y `content_hash`), persistencia de `keys.ver`, `keys.hash` y `firmware.hash`, limpieza de estados obsoletos tras borrado manual, ocultación de `USER CONFIGURATION` cuando ya hay fuente configurada, comprobación remota al entrar en la pestaña **Keys & Firmware** (`GET /api/library?check=force`, además de `L3` manual sin repetir cada 1.5 s) y diálogo modal de confirmación cuando ya está al día (**Keep current** / **Force re-download**). Pasa 122/122 pruebas en PC (ASAN/UBSAN), compila sin warnings y quedó desplegada y verificada en vivo en la PS5 (`keys.ver` y `firmware.ver` en `23.5.0`, `upToDate: true`, modal y `?check=force` comprobados).
- Añadido esqueleto `native/keys.conf` y creación/migración atómica automática al formato `(v1)` en `/data/switchstore/keys.conf` (`ensure_keys_conf()` en `switchd.c`): conserva valores existentes y comenta opciones no usadas sin sobrescribir archivos que ya tengan la cabecera `(v1)`. Pasa 125/125 pruebas en PC (ASAN/UBSAN), binarios limpios sin URLs embebidas desplegados y verificados en vivo en la PS5 (`migrated to v1 format`, `setup: remote check done (keys=23.5.0 fw=23.5.0)`).
- PR #4 actualizado a la v2.9.19 (`3bb8ff3`), sin conflictos. Probado en la consola como `2.9.19-prtest`: arranque, catálogo,
  una descarga al USB y Library. La versión anterior quedó en `/data/homebrew/PPSA99422-respaldo`.

## Pendiente

- [x] Completar el SDK en `.deps/` y compilar la v2.9.18 sin cambios
- [x] Abrir `2.9.18-mods` en la consola y revisar los registros
- [ ] Comprobar un juego real en Library con `2.9.18-mods.9` (copiada y arrancada en la consola)
- [ ] Probar en la consola `2.9.18-mods.11` (`.nsz`, RAR5, fallback de mirrors, `L3` y pestaña `Keys & Firmware`)
- [ ] Ver `roadmap.md`
