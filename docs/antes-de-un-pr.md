---
tags: [action-man, ps5, pr]
actualizado: 2026-12-18
---

# Antes de abrir un PR

Las ramas `odob-ports` y `mods` son **personales** y no se envían nunca como PR. Un PR sale siempre de una rama nueva
creada desde `main`, que es igual que el original.

## Qué no debe subirse

| Cambio personal | Dónde |
|---|---|
| Actualizaciones apagadas | `update_restore_pending` y `update_check_run` en `native/service/switchd.c` |
| Envío de registros apagado | `diag_upload_now` en `native/service/switchd.c` |
| Versión `2.9.19-mods.N` | `SVC_VERSION` en `switchd.c` y `APP_VERSION` en `native/src/main.c` |
| Documentación y script propios | `AGENTS.md`, `CLAUDE.md`, `docs/*.md`, `native/tools/build-local.sh`, `native/tools/test-drives.sh`, `native/tools/test_drives.py` |

En el código, cada cambio personal lleva la marca `NO-PR`. Todo cambio personal nuevo debe llevarla
y añadirse a esta tabla.

## Pasos

1. Guardar en commits separados lo personal y lo que se quiera proponer. Nunca mezclarlos.
2. Crear la rama del PR desde el original y traer solo los commits elegidos:

   ```bash
   git fetch origin
   git switch -c pr/<nombre> origin/main
   git cherry-pick <commit>
   ```

3. Comprobar que no se coló nada personal:

   ```bash
   git diff --name-only origin/main...HEAD
   git grep -n -e "NO-PR" -e "[0-9]-mods"
   ```

   La primera lista solo debe tener los archivos del cambio propuesto. La segunda debe salir vacía.
   Si no, **no subir**.

4. Pedir confirmación al dueño antes de hacer push o abrir el PR.
