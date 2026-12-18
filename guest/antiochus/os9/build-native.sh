#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Inside Tiger. Each output directory must be new.
set -eu
: "${PT_TIGER_CC:?Set PT_TIGER_CC to the extracted devkit/bin/ppc-cc}"
case "${1:-}" in
    legacy) version=10.0; extra='-DPT_LEGACY -mlong-double-64 -static-libgcc -fno-builtin -Wl,-flat_namespace' ;;
    tiger) version=10.4; extra='-static-libgcc' ;;
    *) echo 'Usage: build-native.sh legacy|tiger NEW_DIRECTORY' >&2; exit 2 ;;
esac
mkdir "$2"
out=$(cd "$2" && pwd)
cd "$(dirname "$0")"
app="$out/Antiochus.app/Contents"
mkdir -p "$app/MacOS"
export PT_DEPLOYMENT_TARGET=$version
"$PT_TIGER_CC" -DPT_TIGER $extra -std=gnu99 -O2 -mcpu=750 -mno-altivec -mno-fused-madd \
    -fno-fast-math -fno-common -Wall -Wextra native.m gl.c pharos.c pharos_ref.c pixels.c voyage.c \
    -framework Cocoa -framework ApplicationServices -framework OpenGL -o "$app/MacOS/Pharos"
printf APPLAnG9 >"$app/PkgInfo"
cat >"$app/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>org.ptolemy.antiochus.pharos.$1</string>
<key>CFBundleExecutable</key><string>Pharos</string>
<key>CFBundleName</key><string>Antiochus</string>
<key>CFBundleVersion</key><string>3</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleSignature</key><string>AnG9</string>
<key>LSMinimumSystemVersion</key><string>$version</string>
</dict></plist>
EOF
printf 'gl\n' >"$out/Antiochus.run"
echo "$out/Antiochus.app"
