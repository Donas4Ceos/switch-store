#!/bin/bash
# Runs the real console service on a PC (WSL/Linux) and checks the download
# destinations end to end: real mounts, real downloads from a local web server.
# Needs the libraries in .deps/host/root (see docs/compilar-y-probar.md).
set -e
NATIVE="$(cd "$(dirname "$0")/.." && pwd)"
HOST="$NATIVE/../.deps/host/root/usr"
LIB="$HOST/lib/x86_64-linux-gnu"
B="$(mktemp -d /tmp/actionman-test.XXXXXX)"
mkdir -p "$B/data" "$B/mnt/usb0" "$B/mnt/usb1" "$B/mnt/ext1"
S="$NATIVE/service"
D="$B/data"
gcc -std=gnu11 -g -fsanitize=address,undefined -w -D_GNU_SOURCE -DSVC_PORT=34999 \
    "-DDATA_ROOT=\"$D/switchstore\"" "-DEGL_ROOT=\"$D/egl\"" "-DEGL_ROMS=\"$D/egl/roms\"" "-DEGL_UPD=\"$D/egl/updates\"" \
    "-DDRIVE_MNT=\"$B/mnt\"" -DFW_MIN_NCAS=2 -DFW_MIN_BYTES=64 ${TEST_CFLAGS:-} \
    -I"$S" -I"$S/vendor/cjson" -I"$S/vendor/sqlite" -I"$HOST/include" -I"$HOST/include/x86_64-linux-gnu" \
    "$S/switchd.c" "$S/extract.c" "$S/cookies.c" "$S/sharezip.c" "$S/nsz.c" "$S/vendor/cjson/cJSON.c" "$S/vendor/sqlite/sqlite3.c" \
    -o "$B/switchd" -L"$LIB" -Wl,-rpath,"$LIB" -Wl,--allow-shlib-undefined -lcurl -larchive -lssl -lcrypto -lzstd -lz -lpthread -lm -ldl
# private mount and network namespaces: nothing is mounted on the real system
# and the service cannot reach the internet
exec unshare -rmn python3 "$NATIVE/tools/test_drives.py" "$B"
