#!/usr/bin/env bash
# Double-click launcher for macOS Finder — djAI graphical installer.
# Opens a single window with buttons; no terminal knowledge needed.
cd "$(dirname "$0")"
python3 djai_installer.py "$@"
rc=$?
if [ $rc -ne 0 ]; then
  echo ""
  read -r -p "Press Enter to close..." _
fi
