#!/bin/sh
# Builds djai_cast for the goggles (aarch64, Android NDK on PATH).
set -eu
cd "$(dirname "$0")"
OUT="${OUT:-../../mods/build}"            # shipped with the UI mods (gitignored)
mkdir -p "$OUT"
aarch64-linux-android28-clang -O2 -Wall -Wextra -static -s -o "$OUT/djai_cast" djai_cast.c
file "$OUT/djai_cast"
