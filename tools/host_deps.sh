#!/usr/bin/env bash
# Publish djAI's helper binaries as GitHub release assets, so the app can
# download + SHA-256-verify them on first use (see installer/deps.py).
#
# This PUBLISHES publicly -- run it only with the maintainer's consent. It uploads
# whatever binaries it finds in the staging dir; adb is NOT hosted here (the app
# fetches it from Google's official platform-tools).
#
# toolya is grom-labs' AGPL-3.0 code with a local change: its corresponding
# source MUST already be public (SkinyShark/toolya) before you host the binary.
# The release notes link to it.
#
# Usage:
#   tools/host_deps.sh <staging-dir> [tag]
# where <staging-dir> holds any of: toolya  ffmpeg  ffplay  libusb-1.0.0.dylib
# (all macOS arm64). Default tag: deps-macos-arm64-v1
#
# It computes each file's sha256, creates/updates the release, uploads the
# assets, and prints the exact installer/deps.py manifest lines to paste.
set -euo pipefail

REPO="SkinyShark/djAI"
PLATFORM="darwin-arm64"
STAGE="${1:?usage: host_deps.sh <staging-dir> [tag]}"
TAG="${2:-deps-macos-arm64-v1}"
TOOLYA_SRC="https://github.com/SkinyShark/toolya"

# --- safety: never publish from the wrong GitHub identity -------------------
ACTIVE="$(gh api user -q .login 2>/dev/null || echo "")"
if [ "$ACTIVE" != "SkinyShark" ]; then
  echo "ABORT: gh active account is '$ACTIVE', not SkinyShark." >&2
  echo "Run: gh auth switch --user SkinyShark" >&2
  exit 2
fi

# Components this script knows how to host (filename in staging -> asset name).
declare -a NAMES=(toolya ffmpeg ffplay "libusb-1.0.0.dylib")

echo "repo:     $REPO"
echo "tag:      $TAG"
echo "platform: $PLATFORM"
echo "staging:  $STAGE"
echo

# --- gather present binaries + hashes ---------------------------------------
declare -a FOUND=() ASSET=() SHA=()
for n in "${NAMES[@]}"; do
  f="$STAGE/$n"
  [ -f "$f" ] || { echo "  skip  $n  (not in staging)"; continue; }
  s="$(shasum -a 256 "$f" | awk '{print $1}')"
  a="${n}-${PLATFORM}"                       # e.g. toolya-darwin-arm64
  FOUND+=("$f"); ASSET+=("$a"); SHA+=("$s")
  echo "  have  $n  -> asset $a  sha256 ${s:0:16}…"
done
[ "${#FOUND[@]}" -gt 0 ] || { echo "nothing to host in $STAGE" >&2; exit 1; }

# --- confirm before publishing ----------------------------------------------
echo
read -r -p "Publish ${#FOUND[@]} asset(s) to $REPO release $TAG? [y/N] " ok
[ "$ok" = "y" ] || [ "$ok" = "Y" ] || { echo "cancelled."; exit 0; }

# --- create/ensure release, upload assets (clobber) -------------------------
if ! gh release view "$TAG" -R "$REPO" >/dev/null 2>&1; then
  gh release create "$TAG" -R "$REPO" \
    --title "djAI helper binaries ($PLATFORM)" \
    --notes "Prebuilt helper binaries the djAI app downloads + SHA-256-verifies on first use (adb comes from Google's platform-tools, not hosted here). toolya is grom-labs' AGPL-3.0 tool, rebuilt clean; corresponding source: $TOOLYA_SRC"
fi
for i in "${!FOUND[@]}"; do
  # upload under the asset name (gh uses '#' to rename on upload)
  gh release upload "$TAG" -R "$REPO" --clobber "${FOUND[$i]}#${ASSET[$i]}"
done

# --- print the deps.py pin lines --------------------------------------------
BASE="https://github.com/$REPO/releases/download/$TAG"
echo
echo "=== paste into installer/deps.py  DEPS[('darwin','arm64')] ==="
for i in "${!FOUND[@]}"; do
  echo "  # ${ASSET[$i]}"
  echo "  \"url\":    \"$BASE/${ASSET[$i]}\","
  echo "  \"sha256\": \"${SHA[$i]}\","
done
echo "=============================================================="
