#!/bin/bash
# Build the native Switch Store PS5 app (PPSA99420).
#
# Run inside WSL where the PS5 payload SDK lives (from the repo root):
#   bash native/build.sh
# then deploy from Windows:
#   powershell -File native\tools\deploy.ps1 -Host_ <console-ip>
#
# Needs: /opt/ps5-payload-sdk (from the pacbrew ps5-payload-dev tarball) and the
#        homebrew SDL2 / SDL2_ttf / SDL2_image archives in its target/user/homebrew,
#        llvm-21 / lld-21 on PATH (prospero-clang resolves them via llvm-config-21),
#        clang++ + zlib (host side), python3.
#
# The title pipeline (ps5-pie.ld + app_crt.cpp + ps5-native-tool link/self) comes
# from Ken/BlackBearReloaded's ps5-homebrew-ui / ps5-native-app-boilerplate
# (GPL-3.0-or-later, see tools/ps5app/LICENSE-ps5-homebrew-ui.txt) - the same
# toolchain EglantinePS5 is built with. sce_module/libc.prx is the clean-room
# runtime from that boilerplate.
set -e
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
SDK="$PS5_PAYLOAD_SDK"
HB="$SDK/target/user/homebrew"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$ROOT/src"
BUILD="$ROOT/build"
PKG="$ROOT/package/PPSA99420"
P5="$ROOT/tools/ps5app"

mkdir -p "$BUILD/obj" "$BUILD/host" "$PKG"

# 0. fonts (embedded Inter family, SIL Open Font License)
FONTS_DIR="$ROOT/assets/fonts"
if [ ! -f "$SRC/fonts.h" ] || [ "$FONTS_DIR/Inter-SemiBold.ttf" -nt "$SRC/fonts.h" ]; then
    python3 "$ROOT/tools/embed_fonts.py" "$FONTS_DIR" "$SRC/fonts.h"
fi

# 1. host tool: ps5-native-tool (PIE -> PS5 ELF converter + fself signer)
if [ ! -x "$BUILD/host/ps5-native-tool" ]; then
    HOSTCXX=$(command -v clang++ || command -v clang++-18 || command -v clang++-19 || command -v g++)
    for n in native_app_builder self_container elf_object sce_module_writer; do
        "$HOSTCXX" -std=c++20 -O2 -Wall -Wextra -c "$P5/$n.cpp" -o "$BUILD/host/$n.o"
    done
    "$HOSTCXX" "$BUILD/host/native_app_builder.o" "$BUILD/host/self_container.o" \
        "$BUILD/host/elf_object.o" "$BUILD/host/sce_module_writer.o" \
        -lz -o "$BUILD/host/ps5-native-tool"
fi

# 2. compile the app (objects only - the SDK's clang wrapper supplies the target)
CFLAGS="-std=c11 -O2 -Wall -Wextra -Wno-unused-function -ffunction-sections -fdata-sections -I$SRC -I$HB/include -I$HB/include/SDL2"
for f in main ui net json compat app_heap browser_dialog; do
    "$SDK/bin/prospero-clang" $CFLAGS -c "$SRC/$f.c" -o "$BUILD/obj/$f.o"
done

# 2b. link-only import stubs for the PS5 WebBrowserDialog (common dialog) API
STUBDIR="$ROOT/tools/stubs/out"
mkdir -p "$STUBDIR"
if [ ! -f "$STUBDIR/libSceWebBrowserDialog.so" ] || [ ! -f "$STUBDIR/libSceCommonDialog.so" ]; then
    HOSTCC=$(command -v clang || command -v clang-18 || command -v clang-19)
    HOSTLLD=$(command -v ld.lld || command -v ld.lld-18 || command -v ld.lld-19 || echo /usr/lib/llvm-21/bin/ld.lld)
    for n in libSceCommonDialog libSceWebBrowserDialog; do
        "$HOSTCC" --target=x86_64-unknown-freebsd -c "$ROOT/tools/stubs/$n.S" -o "$STUBDIR/$n.o"
        "$HOSTLLD" -shared -soname "$n.so" "$STUBDIR/$n.o" -o "$STUBDIR/$n.so"
    done
fi
"$SDK/bin/prospero-clang++" -std=c++20 -O2 -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections \
    -c "$P5/app_crt.cpp" -o "$BUILD/obj/app_crt.o"
"$SDK/bin/prospero-clang++" -std=c++20 -O2 -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections \
    -c "$P5/app_cpp_runtime.cpp" -o "$BUILD/obj/app_cpp_runtime.o"

# 3. link the PIE in the title linker layout (text / rodata / relro / data / dynamic)
# Process-lifetime heap: the default application heap is only a few MB, so the
# malloc family is wrapped into a 128 MiB sceLibcMspace (src/app_heap.c).
"$SDK/bin/prospero-lld" -T "$P5/ps5-pie.ld" --eh-frame-hdr \
    --wrap=malloc --wrap=calloc --wrap=realloc --wrap=free --wrap=posix_memalign --wrap=malloc_usable_size \
    --version-script "$P5/app-symbols.map" -e _start -o "$BUILD/llvm-pie.elf" \
    "$BUILD/obj/app_crt.o" "$BUILD/obj/app_cpp_runtime.o" \
    "$BUILD/obj/main.o" "$BUILD/obj/ui.o" "$BUILD/obj/net.o" "$BUILD/obj/json.o" "$BUILD/obj/compat.o" "$BUILD/obj/app_heap.o" "$BUILD/obj/browser_dialog.o" \
    --start-group \
        "$HB/lib/libSDL2_ttf.a" "$HB/lib/libSDL2_image.a" "$HB/lib/libSDL2.a" \
        "$HB/lib/libfreetype.a" "$HB/lib/libpng16.a" "$HB/lib/libjpeg.a" \
        "$HB/lib/libwebp.a" "$HB/lib/libwebpdemux.a" "$HB/lib/libz.a" "$HB/lib/libbz2.a" "$HB/lib/libm.a" \
    --end-group \
    --as-needed "$STUBDIR/libSceWebBrowserDialog.so" "$STUBDIR/libSceCommonDialog.so" "$SDK"/target/lib/*.so

# 4. PIE -> SCE executable ELF (ET_SCE_DYNEXEC, SCE dynamic imports, ORBI procparam)
"$BUILD/host/ps5-native-tool" link --in "$BUILD/llvm-pie.elf" --out "$BUILD/eboot.elf" \
    --stub "$STUBDIR/libSceWebBrowserDialog.so" --stub "$STUBDIR/libSceCommonDialog.so" \
    --stub-dir "$SDK/target/lib" --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name eboot.elf

# 5. fake-SELF sign -> eboot.bin
"$BUILD/host/ps5-native-tool" self --sign --in "$BUILD/eboot.elf" --out "$PKG/eboot.bin" --magic 0x1D3D154F

echo "built:"
ls -l "$BUILD/llvm-pie.elf" "$BUILD/eboot.elf" "$PKG/eboot.bin"
"$BUILD/host/ps5-native-tool" self --inspect --file "$PKG/eboot.bin"
