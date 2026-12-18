#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
cd "$(dirname "$0")"
out=${1:-../build/os9}
mkdir -p "$out"
out=$(cd "$out" && pwd)
docker run --rm --network none --cpus 1 --platform linux/amd64 \
    -v "$PWD:/src:ro" -v "$out:/out" \
    ghcr.io/autc04/retro68@sha256:dd923969100f408943f73c9618b3c7628686aae819583eecb0ddd1837da6943c \
    /bin/sh -ec 'export SOURCE_DATE_EPOCH=1704067200 TZ=UTC LC_ALL=C
    cmake -S /src -B /out -DCMAKE_TOOLCHAIN_FILE=/Retro68-build/toolchain/powerpc-apple-macos/cmake/retroppc.toolchain.cmake
    cmake --build /out --clean-first -j1
    cd /out
    test -s Antiochus9.bin'
python3 -B macbin.py "$out/Antiochus9.bin" --normalize "$out/Antiochus9.pef"
(cd "$out" && shasum -a 256 Antiochus9.pef Antiochus9.bin)
