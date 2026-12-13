#!/bin/sh
# previews.sh — pictures of the djAI menu pages, made on a PC.
#
#   ./previews.sh [OUT_DIR] [BACKGROUND.ppm]
#
# BACKGROUND is a 1920x1080 P6 picture to look through (default: sky and grass).
set -eu
cd "$(dirname "$0")"
OUT="${1:-/tmp/djai-menu-previews}"
BG="${2:--}"
mkdir -p "$OUT"
gcc -O2 -Wall -Wextra -o "$OUT/djai_menu_test" test_djai_menu.c
T="$OUT/djai_menu_test"
#          file          page row inside view state opacity
"$T" shot "$OUT/fly.ppm"       0 0 1 0 0 70 "$BG"
"$T" shot "$OUT/fly-live.ppm"  0 1 1 0 2 70 "$BG"
"$T" shot "$OUT/record.ppm"    1 1 1 0 1 70 "$BG"
"$T" shot "$OUT/picture.ppm"   2 2 1 0 1 70 "$BG"
"$T" shot "$OUT/list.ppm"      2 2 1 1 1 70 "$BG"
"$T" shot "$OUT/channels.ppm"  0 5 1 2 1 70 "$BG"
"$T" shot "$OUT/clips.ppm"     1 2 1 3 1 70 "$BG"
"$T" shot "$OUT/look-glass.ppm" 4 0 1 0 1 30 "$BG"
"$T" shot "$OUT/back-to-dji.ppm" 6 0 0 0 1 70 "$BG"
"$T" shot "$OUT/system.ppm"    5 2 1 0 1 70 "$BG"
"$T" shot "$OUT/remove-ask.ppm" 5 2 1 4 1 70 "$BG"
"$T" shot "$OUT/remove-done.ppm" 5 2 1 5 1 70 "$BG"
ls -1 "$OUT"/*.ppm
