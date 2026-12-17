#!/usr/bin/env bash
# Build the self-contained djAI.app and package it as djAI.dmg (macOS arm64).
# Output goes to a build dir (default: ./build-out), which should NOT be committed.
#
# Usage: tools/build_app.sh [out-dir]
#
# Goggles-code source: a test build (the default) bakes "develop" into the app,
# so it installs the goggles code from GitHub develop. A release build
# (DJAI_RELEASE=1) bakes nothing -> the app fetches main, as users get it.
# DJAI_STAGE_BRANCH=<branch> picks another branch explicitly.
# Requires: python with PyInstaller (pip install pyinstaller), run on arm64.
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$REPO/build-out}"
PY="${DJAI_PY:-python3}"

if [ -z "${DJAI_STAGE_BRANCH+x}" ]; then
  if [ "${DJAI_RELEASE:-0}" = 1 ]; then DJAI_STAGE_BRANCH=""; else DJAI_STAGE_BRANCH=develop; fi
fi
export DJAI_STAGE_BRANCH

echo "repo: $REPO"
echo "goggles code from: ${DJAI_STAGE_BRANCH:-main}$([ -z "$DJAI_STAGE_BRANCH" ] && echo ' (release build)' || echo ' (test build)')"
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
if [ -n "$DJAI_STAGE_BRANCH" ]; then
  echo "TEST build (goggles code from $DJAI_STAGE_BRANCH) -- do not publish; release with DJAI_RELEASE=1."
else
  echo "Publish the .dmg as a GitHub Release on SkinyShark/djAI (see installer/HOSTING.md)."
fi
