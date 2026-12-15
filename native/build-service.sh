#!/bin/bash
# Build switchd.elf (the console-side service payload) and place it in the
# native title package so the SDL app can start it through elfldr (port 9021).
set -e
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
SDK="$PS5_PAYLOAD_SDK"
HB="$SDK/target/user/homebrew"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SVC="$ROOT/service"
BUILD="$ROOT/build/svc"
PKG="$ROOT/package/PPSA99420"
mkdir -p "$BUILD" "$PKG"

CFLAGS="-std=c11 -O2 -Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-format-truncation -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I$SVC -I$SVC/vendor/cjson -I$SVC/vendor/sqlite -I$HB/include"

CC="$SDK/bin/prospero-clang"
if [ ! -f "$BUILD/sqlite3.o" ] || [ "$SVC/vendor/sqlite/sqlite3.c" -nt "$BUILD/sqlite3.o" ]; then
    echo "compiling sqlite3..."
    "$CC" -std=c11 -O2 -w -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_THREADSAFE=1 -DSQLITE_TEMP_STORE=3 -DSQLITE_DEFAULT_MEMSTATUS=0 -I"$SVC/vendor/sqlite" -c "$SVC/vendor/sqlite/sqlite3.c" -o "$BUILD/sqlite3.o"
fi
for f in switchd extract cookies capture nsz; do
    echo "compiling $f.c..."
    "$CC" $CFLAGS -c "$SVC/$f.c" -o "$BUILD/$f.o"
done
"$CC" -c "$SVC/vendor/cjson/cJSON.c" -O2 -w -I"$SVC/vendor/cjson" -o "$BUILD/cJSON.o"

echo "linking switchd.elf..."
"$CC" -O2 "$BUILD/switchd.o" "$BUILD/extract.o" "$BUILD/cookies.o" "$BUILD/capture.o" "$BUILD/nsz.o" "$BUILD/cJSON.o" "$BUILD/sqlite3.o" \
    -o "$BUILD/switchd.elf" \
    -L"$HB/lib" -lcurl -lpsl -lssl -lcrypto -lzstd -larchive -llzma -lbz2 -lz -lpthread -lm
ls -l "$BUILD/switchd.elf"
cp "$BUILD/switchd.elf" "$PKG/switchd.elf"
echo "built: $PKG/switchd.elf"
