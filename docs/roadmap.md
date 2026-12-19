---
tags: [action-man, ps5, roadmap]
actualizado: 2026-12-18
---

# Roadmap

1. **Elegir dónde descargar** (general y por juego). Programado y probado en el PC. En la consola funciona con USB; falta el M.2.
   Ver `destino-de-descarga.md`.
2. **Avisar si ya lo tienes y poder reemplazarlo.** Programado y probado en el PC (`mods.9`); falta la consola.
3. **PR upstream (abierto).** Fork público `Donas4Ceos/switch-store` (rama `pr/storage-and-library`) → `DoctorXGR/switch-store#4` con las mejoras de almacenamiento y biblioteca de `mods.9`.
4. **Ports de `OdobGames/switch-store` (rama `odob-ports`).**
   - `mods.10`: conversor `.nsz` → `.nsp` (`nsz.c`), escritura asíncrona 16 MB + ruta rápida RAR5 Store (`extract.c`), hasta 3 mirrors de respaldo automáticos y salto a ficha desde Library (`L3`).
   - `mods.11`: pestaña **Keys & Firmware** en Library y funciones originales de OdobGames (`parse_prod_keys_file`, `merge_title_keys_files`, `keys_fetch_async`, `firmware_fetch_async`, `extract_firmware_archive`, etc.) con variables vacías (`KEY_SRC_PROD`, `KEY_SRC_TITLE`, `FW_SRC_URL`) y soporte para `/data/switchstore/keys.conf` + parámetros JSON (sin URLs incluidas; `setup-urls.txt` eliminado).

## Ideas sin decidir

- Mostrar los juegos ocultos y poder reactivarlos
- Manejo de comprimidos sin ROM (`extract_all` → `bundles/` como en OdobGames, o simplemente no ocultar la ficha cuando falla la extracción)
