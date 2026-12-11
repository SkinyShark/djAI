#!/usr/bin/env bash
# Package a built djAI.app into a distributable .dmg (drag-to-Applications).
# Usage: tools/make_dmg.sh <path/to/djAI.app> [out.dmg]
set -euo pipefail

APP="${1:?usage: make_dmg.sh <djAI.app> [out.dmg]}"
OUT="${2:-$(dirname "$APP")/djAI.dmg}"
[ -d "$APP" ] || { echo "no such app: $APP" >&2; exit 1; }
VOL="djAI"

STAGE="$(mktemp -d)/dmg"
mkdir -p "$STAGE"
cp -R "$APP" "$STAGE/"
ln -s /Applications "$STAGE/Applications"      # drag-to-install target

rm -f "$OUT"
hdiutil create -volname "$VOL" -srcfolder "$STAGE" \
  -ov -format UDZO "$OUT" >/dev/null
rm -rf "$(dirname "$STAGE")"

echo "built: $OUT  ($(du -h "$OUT" | awk '{print $1}'))"
