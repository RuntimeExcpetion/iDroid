#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Makes app/res/font/inter.ttf, the font of the app's own screens, from Inter 4.1
# (https://github.com/rsms/inter, SIL Open Font License 1.1, no reserved font name): weights
# 400 to 700 at one optical size, and the scripts of the app's languages that Inter has (Latin
# with Vietnamese, Cyrillic). Needs curl, unzip and fontTools 4.69.1 (pip install
# fonttools==4.69.1), and makes the same file every time.
set -e
cd "$(dirname "$0")/.."
T="$(mktemp -d)"
trap 'rm -r "$T"' EXIT
curl -fsSL -o "$T/inter.zip" https://github.com/rsms/inter/releases/download/v4.1/Inter-4.1.zip
echo "9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e  $T/inter.zip" | sha256sum -c -
unzip -q -o "$T/inter.zip" InterVariable.ttf -d "$T"
fonttools varLib.instancer "$T/InterVariable.ttf" opsz=14 wght=400:700 --no-recalc-timestamp -o "$T/inter.ttf"
U=U+0020-007E,U+00A0-017F,U+018F,U+0192,U+01A0-01A1,U+01AF-01B0,U+0218-021B,U+0237,U+02C6-02DD
U=$U,U+0300-0304,U+0306-030C,U+0323,U+0400-045F,U+0490-0491,U+1E00-1EFF,U+2010-2015,U+2018-201F
U=$U,U+2020-2022,U+2026,U+2030,U+2032-2033,U+2039-203A,U+2044,U+2070-2079,U+2080-2089,U+20AC
U=$U,U+2116,U+2122,U+2190-2193,U+2196-2199,U+2212,U+2248,U+2260,U+2264-2265
pyftsubset "$T/inter.ttf" --unicodes="$U" --layout-features=kern,mark,mkmk,ccmp,locl,calt,tnum \
    --output-file=app/res/font/inter.ttf
