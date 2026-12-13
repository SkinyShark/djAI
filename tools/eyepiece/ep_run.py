#!/usr/bin/env python3
"""Cross-platform host orchestration for the eyepiece screen->goggles stream.

Python replacement for eyepiece_start.sh, so "Computer screen to goggles" works
on Windows (no /bin/bash) exactly as on macOS: push the on-device bridge + runner,
start the runner (it hides the goggles GUI and restores it the moment the bridge
exits -- even if the USB-C cable is pulled), forward the EP port, then run the
screen sender (ep_send) in-process. On any exit the forward is removed and the
bridge nudged to quit; the on-device runner then restores the normal interface.

Env:  ADB   adb command, may carry a transport (e.g. "adb -t 3")
"""
from __future__ import annotations

import os
import shlex
import subprocess
import sys
import time
from pathlib import Path

# This file ships under tools/eyepiece/ both in a dev checkout and inside the
# PyInstaller bundle (collect("tools")); _MEIPASS is the unpacked bundle root.
EP_DIR = (Path(sys._MEIPASS) / "tools" / "eyepiece") if getattr(sys, "frozen", False) \
    else Path(__file__).resolve().parent
BRIDGE = EP_DIR / "eyepiece_bridge"
RUNNER = EP_DIR / "odji_eyepiece_run.sh"
PORT = 42420

# Hide the console window Windows would flash for every adb call.
_NOWIN = {"creationflags": 0x08000000} if sys.platform == "win32" else {}


def _adb_argv():
    raw = os.environ.get("ADB", "adb").strip() or "adb"
    return shlex.split(raw, posix=(sys.platform != "win32")) or ["adb"]


ADB = _adb_argv()


def adb(*args, check=True):
    p = subprocess.run(ADB + list(args), stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, errors="replace",
                       **_NOWIN)
    if p.stdout:
        sys.stdout.write(p.stdout)
        sys.stdout.flush()
    if check and p.returncode != 0:
        raise SystemExit("[ep] adb %s failed (rc=%d)" % (" ".join(args[:2]),
                                                         p.returncode))
    return p


def cleanup():
    print("\n== Stopping: closing the stream; the goggles restore themselves ==",
          flush=True)
    adb("forward", "--remove", "tcp:%d" % PORT, check=False)
    # Belt-and-suspenders for the graceful case (USB still connected): nudge the
    # bridge to exit so the on-device runner restores the interface right away.
    adb("shell", "for p in $(pidof eyepiece_bridge); do kill $p 2>/dev/null; done",
        check=False)
    print("== Done. Normal goggles interface is back. ==", flush=True)


def main():
    screen = sys.argv[1] if len(sys.argv) > 1 else None
    if not BRIDGE.exists():
        raise SystemExit("[ep] missing on-device bridge: %s" % BRIDGE)

    # Clear any leftover forward from a previous run before we start.
    adb("forward", "--remove", "tcp:%d" % PORT, check=False)

    print("== Deploying bridge + on-device runner ==", flush=True)
    adb("push", str(BRIDGE), "/data/local/tmp/eyepiece_bridge")
    adb("push", str(RUNNER), "/data/local/tmp/odji_eyepiece_run.sh")
    adb("shell", "chmod 755 /data/local/tmp/eyepiece_bridge "
                 "/data/local/tmp/odji_eyepiece_run.sh")

    print("== Starting on-device runner (hides GUI, auto-restores on exit) ==",
          flush=True)
    adb("shell", "nohup sh /data/local/tmp/odji_eyepiece_run.sh "
                 ">/data/local/tmp/odji_eyepiece_run.out 2>&1 &")
    time.sleep(4)
    adb("forward", "tcp:%d" % PORT, "tcp:%d" % PORT)

    print("== Stream running. EXIT: BACK on the goggles, Stop in the app, "
          "close the window, or unplug USB. ==", flush=True)

    # Run the screen sender in-process (ep_send sits beside us in EP_DIR).
    sys.path.insert(0, str(EP_DIR))
    try:
        import ep_send
        ep_send.run(screen)
    finally:
        cleanup()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        cleanup()
