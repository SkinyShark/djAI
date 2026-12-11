#!/usr/bin/env bash
# Build the self-contained djAI.app and package it as djAI.dmg (macOS arm64).
# Output goes to a build dir (default: ./build-out), which should NOT be committed.
#
# Usage: tools/build_app.sh [out-dir]
# Requires: python with PyInstaller (pip install pyinstaller), run on arm64.
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$REPO/build-out}"
PY="${DJAI_PY:-python3}"

echo "repo: $REPO"
echo "out:  $OUT"
command -v "$PY" >/dev/null || { echo "python not found ($PY)" >&2; exit 1; }
"$PY" -c "import PyInstaller" 2>/dev/null || {
  echo "PyInstaller missing -> pip install pyinstaller" >&2; exit 1; }

echo "=== PyInstaller (arm64) ==="
arch -arm64 "$PY" -m PyInstaller --clean --noconfirm \
  --distpath "$OUT/dist" --workpath "$OUT/work" \
  "$REPO/installer/djai.spec"

echo "=== .dmg ==="
"$REPO/tools/make_dmg.sh" "$OUT/dist/djAI.app" "$OUT/djAI.dmg"

echo
echo "done:"
echo "  app: $OUT/dist/djAI.app"
echo "  dmg: $OUT/djAI.dmg"
echo "Publish the .dmg as a GitHub Release on SkinyShark/djAI (see installer/HOSTING.md)."
