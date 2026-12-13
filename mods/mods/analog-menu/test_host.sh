#!/bin/sh
# Checks for the djAI menu on a PC (no goggles needed).
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/djai_menu_test"
gcc -O2 -Wall -Wextra -o "$OUT" test_djai_menu.c
"$OUT"
