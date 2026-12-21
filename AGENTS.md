# Action_Man

Copia local de [DoctorXGR/switch-store](https://github.com/DoctorXGR/switch-store) para
modificarla. Base: v2.9.19 (`d713ac2`). `main` queda igual que el original; los cambios van en `odob-ports`.
`mods` es la versión personal anterior (`2.9.18-mods.9`), ya incluida en `odob-ports`; no se actualiza.

Es una app de PS5 con jailbreak (`PPSA99422`) que muestra un catálogo, descarga archivos y los
deja en las carpetas de EglantinePS5. Incluye un servidor opcional para PC.

## Dónde está cada cosa

| Ruta | Qué es |
|---|---|
| `native/src/main.c` | Interfaz de la PS5 (SDL2) |
| `native/service/switchd.c` | Servicio: catálogo, descargas, biblioteca, actualización, diagnóstico, API |
| `native/service/extract.c` | Descompresión con libarchive |
| `native/updater.c` | Payload que reemplaza los archivos al actualizar |
| `server.mjs`, `lib/`, `web/` | Servidor y web para PC (Node ≥ 22, sin dependencias) |
| `docs/arquitectura.md` | Cómo funciona por dentro, con líneas de código |
| `docs/compilar-y-probar.md` | Entorno, compilación, pruebas y versión |
| `docs/antes-de-un-pr.md` | Qué cambios son personales y cómo dejarlos fuera de un PR |
| `docs/roadmap.md` | Qué se va a hacer y en qué orden |
| `docs/destino-de-descarga.md` | Diseño para elegir disco y ejemplos de otros homebrews |
| `docs/bitacora.md` | Qué se ha hecho y qué falta |

## Reglas

- **Licencia:** `native/` es GPL-3.0-or-later. Lo demás es propietario desde después de v2.9.13:
  el `LICENSE` no permite modificarlo ni redistribuirlo sin permiso escrito. Trabajar en `native/`.
- **No compartir el entorno:** nada se instala de forma global ni se toca `/opt/ps5-payload-sdk`,
  que usan otros proyectos. Las dependencias van en `.deps/` de este repo.
- **`switchd.c` se compila dos veces:** en `switchd.elf` y dentro de `eboot.bin` (`-DSWITCHD_INPROC`).
  Tras cambiarlo hay que ejecutar los dos scripts de compilación.
- **PR:** `odob-ports` y `mods` son personales y nunca se envían. Antes de cualquier PR, seguir
  `docs/antes-de-un-pr.md`. Todo cambio personal en el código lleva la marca `NO-PR`.
- **Apagado en esta versión:** la autoactualización y el envío de registros a ntfy.sh.
  No reactivarlos al fusionar cambios del original.
- **Consola:** pedir permiso antes de subir o borrar algo, o tocar otras apps. Mientras estemos probando, se puede abrir y cerrar `PPSA99422` automáticamente (manda sobre `/ps5-test` para esta app).
- **Ejemplos de otros homebrews:** usar la skill `ps5-ref`; no leer repos enteros.
- Al cambiar algo importante, actualizar `docs/bitacora.md` y la nota
  `Action_Man/Action_Man.md` del vault de Obsidian.
