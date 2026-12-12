#!/usr/bin/env bash
# Double-click launcher for macOS Finder — djAI graphical installer.
# Opens a single window with buttons; no terminal knowledge needed.
cd "$(dirname "$0")"

# Pick a Python that has BOTH tkinter (for the window) and, ideally, pyusb
# (for enabling ADB over DUML). Prefer the first interpreter that imports
# tkinter; adb/ffmpeg are expected on PATH (add Homebrew if present).
[ -d /opt/homebrew/bin ] && export PATH="/opt/homebrew/bin:$PATH"

PYBIN=""
for cand in \
  /Library/Frameworks/Python.framework/Versions/3.12/bin/python3 \
  /Library/Frameworks/Python.framework/Versions/Current/bin/python3 \
  python3 python3.12 /usr/bin/python3 ; do
  if command -v "$cand" >/dev/null 2>&1 && "$cand" -c 'import tkinter' >/dev/null 2>&1; then
    PYBIN="$cand"; break
  fi
done

if [ -z "$PYBIN" ]; then
  echo "Kein Python mit Tkinter gefunden."
  echo "  macOS (Homebrew):  brew install python-tk"
  echo "  oder klassisch:    python3 installer/installer.py --menu"
  read -r -p "Press Enter to close..." _
  exit 1
fi

"$PYBIN" djai_installer.py "$@"
rc=$?
if [ $rc -ne 0 ]; then
  echo ""
  read -r -p "Press Enter to close..." _
fi
