---
tags: [action-man, ps5, compilar]
actualizado: 2026-12-18
---

# Compilar y probar

## Estado del entorno (2026-12-18)

**Compila.** La v2.9.18 sin cambios se generó aquí con clang 18, aunque el README pide LLVM 21.

| En `.deps/` (ignorado por Git, 960 MB) | Origen |
|---|---|
| `dl/ps5-payload-dev.tar.gz` | `ps5-payload-dev/pacbrew-repo` v0.41.1 |
| `dl/SwitchStore-PPSA99422-v2.9.18.zip` | Release oficial; aporta `libc.prx` |
| `sdk/`, `official/` | Los dos anteriores extraídos |

Los SHA-256 de ambas descargas coinciden con los de GitHub. No se usa ni se cambia `/opt/ps5-payload-sdk`.

Comparada con la oficial: mismos módulos del sistema, mismas versiones de OpenSSL y libarchive, y
`libc.prx`, icono y `param.json` idénticos. Los ejecutables no son iguales byte a byte.
**No se ha probado en la consola.**

## Compilar

Desde PowerShell, en la raíz del repo:

```powershell
wsl.exe -d Ubuntu -- bash native/tools/build-local.sh
```

Genera la app completa en `native/package/PPSA99422/`. Si falta `.deps/`, volver a bajar los dos
archivos a `.deps/dl/`; el script los extrae.

## Versión

Subirla en tres sitios: `package.json`, `APP_VERSION` (`native/src/main.c`) y `SVC_VERSION`
(`native/service/switchd.c`). En `odob-ports`, las dos últimas llevan el sufijo `-mods.N`.
**Subir N antes de cada copia a la consola:** con el mismo número, la app sigue usando el servicio anterior. Si app y servicio no coinciden, la app reinicia el servicio.
`sync_param.py` actualiza `param.json` al compilar.

## Probar

- El repo no trae pruebas automáticas.
- Servidor de PC: `node server.mjs` (puerto 8799).
- Consola: mientras estemos probando, el agente puede cerrar y abrir `PPSA99422` automáticamente; con permiso para subir, usar `native\tools\deploy.ps1 -Host_ <ip>` (FTP 2121) o `ps5upload`. Después leer los dos registros.
- Para volver atrás: instalar el ZIP oficial v2.9.18.

## Prueba de descargas en el PC

```bash
wsl.exe -d Ubuntu -- bash native/tools/test-drives.sh
```

Ejecuta el servicio real sin acceso a internet, con discos simulados y un servidor local.
Las librerías están en `.deps/host/root`: paquetes de Ubuntu descomprimidos con `.deps/host-setup.sh`,
más `libarchive-dev` (`.deps/h3.sh`). No se instala nada en el sistema.

## Actualizar desde el original

```bash
git fetch origin
git switch main && git merge --ff-only origin/main
git switch mods && git merge main
```
