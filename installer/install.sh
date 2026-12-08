#!/usr/bin/env bash
# AnalG3N — One-Click Permanent Analog FPV & QoL Installer (macOS / Linux)
# https://codeberg.org/yi5/AnalG3N (based on OpenDJI)
set -euo pipefail
cd "$(dirname "$0")"

export PATH="/opt/homebrew/bin:/usr/local/bin:$HOME/Library/Android/sdk/platform-tools:$HOME/Android/Sdk/platform-tools:$PATH"
export DYLD_LIBRARY_PATH="/opt/homebrew/lib:/usr/local/lib:${DYLD_LIBRARY_PATH:-}"

PYTHON="python3"
if ! command -v "$PYTHON" >/dev/null 2>&1; then
    echo "[FAIL] python3 was not found. Please install Python 3."
    exit 1
fi

# Auto-bootstrap local .venv with pyusb if system python3 lacks pyusb
if ! "$PYTHON" -c "import usb.core" >/dev/null 2>&1; then
    if [ -x ".venv/bin/python3" ] && ".venv/bin/python3" -c "import usb.core" >/dev/null 2>&1; then
        PYTHON=".venv/bin/python3"
    else
        echo "[INFO] Setting up local Python environment (pyusb) for USB-OTG/DUML..."
        if "$PYTHON" -m venv .venv >/dev/null 2>&1 && ".venv/bin/pip" install --quiet pyusb >/dev/null 2>&1; then
            PYTHON=".venv/bin/python3"
        else
            echo "[WARN] Could not auto-install pyusb (offline?)."
            echo "       If ADB is already active, the installer will still proceed."
        fi
    fi
fi

"$PYTHON" installer.py "$@"
