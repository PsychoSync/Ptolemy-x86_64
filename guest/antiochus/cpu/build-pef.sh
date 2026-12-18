#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
test "$#" = 2 && test -s "$1/cases.bin"
mkdir "$2"
out=$(cd "$2" && pwd)
s=$(cd "$(dirname "$0")" && pwd)
mkdir "$out/input"
cp "$s/core.h" "$out/input/"
cp -R "$s/pef" "$out/input/"
cp "$1/cases.bin" "$out/input/pef/"
docker run --rm --pull=never --network none --platform linux/amd64 --cpus 1 \
    -e EXCEPTION_PROBE="${EXCEPTION_PROBE:-OFF}" -v "$out/input:/src:ro" -v "$out:/out" \
    ghcr.io/autc04/retro68@sha256:dd923969100f408943f73c9618b3c7628686aae819583eecb0ddd1837da6943c \
    /bin/sh -ec 'export SOURCE_DATE_EPOCH=1704067200 TZ=UTC LC_ALL=C
    cmake -DEXCEPTION_PROBE="$EXCEPTION_PROBE" -S /src/pef -B /out -DCMAKE_TOOLCHAIN_FILE=/Retro68-build/toolchain/powerpc-apple-macos/cmake/retroppc.toolchain.cmake
    cmake --build /out -j1'
sed 's/Antiochus9/AntiochusC/g;s/AnG9/AnC1/g' "$s/../os9/macbin.py" >"$out/macbin.py"
python3 -B "$out/macbin.py" "$out/AntiochusC.bin" --normalize "$out/AntiochusC.pef"
