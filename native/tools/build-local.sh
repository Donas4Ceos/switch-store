#!/bin/bash
# Compila todo con el SDK y el ZIP oficial guardados en .deps/dl (ver docs/compilar-y-probar.md).
set -eo pipefail
cd "$(dirname "$0")/../.."
D=$PWD/.deps
if [ ! -d $D/sdk/opt/ps5-payload-sdk/bin ]; then mkdir -p $D/sdk; tar xzf $D/dl/ps5-payload-dev.tar.gz -C $D/sdk; fi
mkdir -p $D/official && [ -f $D/official/PPSA99422/eboot.bin ] || python3 -I -m zipfile -e $D/dl/SwitchStore-PPSA99422-v2.9.18.zip $D/official
export PS5_PAYLOAD_SDK=$D/sdk/opt/ps5-payload-sdk
export PATH=/usr/bin:/bin
P=native/package/PPSA99422
mkdir -p $P/sce_module $P/sce_sys
cp $D/official/PPSA99422/sce_module/libc.prx $P/sce_module/
cp docs/icon.png $P/sce_sys/icon0.png
bash native/build-service.sh
bash native/build.sh
