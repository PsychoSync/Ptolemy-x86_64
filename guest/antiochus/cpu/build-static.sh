#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Use only a local copy of the same RetroPPC image as Antiochus9.
set -eu
test "$#" = 1 || { echo 'usage: build-static.sh NEW-DIRECTORY' >&2; exit 2; }
mkdir "$1"
out=$(cd "$1" && pwd)
cd "$(dirname "$0")"
docker run --pull=never --rm --network none --cpus 1 --platform linux/amd64 \
    -v "$PWD:/src:ro" -v "$out:/out" \
    ghcr.io/autc04/retro68@sha256:dd923969100f408943f73c9618b3c7628686aae819583eecb0ddd1837da6943c \
    /bin/sh -ec 'cd /out
    powerpc-apple-macos-gcc -std=gnu99 -Wall -Wextra -Werror -mcpu=750 -mno-altivec \
        -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns \
        -O2 -x c -c /src/core.h -o bench.o
    powerpc-apple-macos-objdump -r bench.o > relocs.txt
    if grep -F "RELOCATION RECORDS FOR [.text]" relocs.txt; then exit 1; fi
    powerpc-apple-macos-objdump -d bench.o > bench.dis
    grep -F "00000000 <.bench>:" bench.dis
    powerpc-apple-macos-objcopy -O binary -j .text bench.o core.bin'
for profile in g4 g3; do
    arg=
    if [ "$profile" = g3 ]; then arg=--g3; fi
    python3 -B generate.py "$out/$profile" $arg
    python3 -B image.py "$out/$profile" "$out/core.bin"
done
