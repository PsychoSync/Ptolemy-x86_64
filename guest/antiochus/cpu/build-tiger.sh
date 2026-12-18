#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
: "${PT_TIGER_CC:?Set PT_TIGER_CC to devkit/bin/ppc-cc}"
test "$#" = 2 && test -s "$1" && test ! -e "$2" || { echo 'usage: build-tiger.sh CASES.BIN NEW-EXE' >&2; exit 2; }
export PT_DEPLOYMENT_TARGET=10.2
"$PT_TIGER_CC" -O2 -std=gnu99 -Wall -Wextra -mcpu=750 -mno-altivec -fno-fast-math -fno-common \
    -static-libgcc -mlong-double-64 -fno-builtin -Wl,-flat_namespace -Wl,-sectcreate,__DATA,__acases,"$1" \
    "$(dirname "$0")/native.c" -o "$2"
