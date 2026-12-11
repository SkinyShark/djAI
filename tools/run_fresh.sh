#!/usr/bin/env bash
# Launch djAI.app as a "fresh Mac" user would: no Homebrew (or anything) on PATH.
# A real user gets exactly this by double-clicking the .app in Finder (a GUI app
# does NOT inherit your shell PATH). This reproduces it from a terminal so you
# can watch the logs.
#   tools/run_fresh.sh <path/to/djAI.app>
set -euo pipefail
APP="${1:?usage: run_fresh.sh <djAI.app>}"
BIN="$APP/Contents/MacOS/djAI"
[ -x "$BIN" ] || { echo "no app binary: $BIN" >&2; exit 1; }
echo "launching fresh-user djAI (PATH=/usr/bin:/bin:/usr/sbin:/sbin, no brew)…"
exec env -i HOME="$HOME" USER="${USER:-user}" TMPDIR="${TMPDIR:-/tmp}" \
  PATH="/usr/bin:/bin:/usr/sbin:/sbin" "$BIN"
