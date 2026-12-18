#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
: "${PT_TIGER_CC:?Use devkit/bin/ppc-cc inside Tiger}"
test "$#" = 1
mkdir "$1"
out=$(cd "$1" && pwd)
cd "$(dirname "$0")"
export PT_DEPLOYMENT_TARGET=10.2
cc_guest() {
    "$PT_TIGER_CC" -O2 -std=gnu99 -Wall -Wextra -mcpu=750 -mno-altivec -fno-common \
      -fno-fast-math -mlong-double-64 -static-libgcc "$@"
}
cc_guest exceptions.c -o "$out/ac1-traps"
cc_guest -Wa,-force_cpusubtype_ALL -Wl,-force_cpusubtype_ALL threads.c hold.S -o "$out/ac1-threads"
cc_guest -fno-builtin work.c -o "$out/ac1-work"
cc_guest -mcpu=7400 -maltivec -mabi=altivec -fno-strict-aliasing media-vmx.c -o "$out/ac1-vmx"
export PT_DEPLOYMENT_TARGET=10.4
cc_guest -DFFT -framework Accelerate work.c -o "$out/ac1-vdsp"
