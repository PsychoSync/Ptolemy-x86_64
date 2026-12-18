#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Host unit test only. No hypervisor, no Apple kernel. Needs Apple Silicon.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$S/../../.." && pwd)
test "$#" = 2 || { echo 'usage: host-test.sh STATIC-PACKET NEW-WORK-DIR' >&2; exit 2; }
mkdir "$2"
set -- "$(cd "$1" && pwd)" "$(cd "$2" && pwd)"
cd "$T"
# The native ABI reserves x18. Only this private test copy changes allocation and W^X.
python3 -B - "$2/jit.c" <<'PY'
import sys
from pathlib import Path
src=Path('epicycle/jit.c').read_text()
for a,b in [('{15, 18, 19, 20,','{15, 19, 20,'),('NPOOL = 9,','NPOOL = 8,'),
            ('MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);','MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);'),
            ('        int why = enter(c, code);','        pthread_jit_write_protect_np(1);\n        int why = enter(c, code);\n        pthread_jit_write_protect_np(0);'),
            ('        buf = mmap(0, 64','        pthread_jit_write_protect_np(0);\n        buf = mmap(0, 64')]:
    if src.count(a)!=1: raise SystemExit('host fixture needs review')
    src=src.replace(a,b)
Path(sys.argv[1]).write_text(src)
PY
unset PT_INTERP_RANGE PT_CHECK PT_FP_FR PT_CPU_FAST PT_MAXBLK PT_STATS PT_PROF
build() {
    clang -std=gnu11 -D_DARWIN_C_SOURCE -O2 -Iepicycle "$@" epicycle/interp.c epicycle/altivec.c epicycle/mmu.c -lm
}
build tests/user-range-jit.c -o "$2/range"
"$2/range"
build -DHOST_JIT "$S/host.c" "$2/jit.c" -o "$2/jit-stand"
build "$S/host.c" -o "$2/stand"
python3 -B "$S/controls.py" "$1" "$2/jit-stand" "$2"
for mode in jit ref all; do
    case "$mode" in
        jit) set -- "$1" "$2" "$2/jit-stand" ;;
        ref) export PT_INTERP_RANGE=18002000-18004000 ;;
        all) unset PT_INTERP_RANGE; set -- "$1" "$2" "$2/stand" ;;
    esac
    "$3" "$1/antiochus-cpu" >"$2/$mode.bin" 2>"$2/$mode.txt"
done
python3 -B "$S/compare.py" "$1" "$2/jit.bin" "$2/ref.bin" "$2/check"
python3 -B "$S/compare.py" "$1" "$2/all.bin" "$2/ref.bin" "$2/check-all"
