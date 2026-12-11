#!/bin/bash
# Live PC screen into the DJI Goggles 3 (eyepiece, VIDEO0 plane, up to 100 fps).
#
# IN:   run this script (optionally with an avfoundation screen index, e.g. "4:none").
# OUT:  any of these, all safe --
#         - short BACK on the goggles
#         - Stop in the app / Ctrl-C here
#         - just unplug the USB-C cable
#       The normal goggles interface is restored by odji_eyepiece_run.sh ON the
#       goggles, right after the bridge exits -- so it works even when the PC can
#       no longer reach the device (USB unplugged).
#
# Needs: root ADB + SELinux permissive (toolya session), eyepiece_bridge built.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
BRIDGE="$HERE/eyepiece_bridge"
RUNNER="$HERE/odji_eyepiece_run.sh"
SCREEN="${1:-3:none}"

cleanup() {
  trap - EXIT INT TERM   # run once (INT/TERM then EXIT would fire it twice)
  echo
  echo "== Stopping: closing the stream; the goggles restore themselves =="
  adb forward --remove tcp:42420 >/dev/null 2>&1
  # Belt-and-suspenders for the graceful case (USB still connected): nudge the
  # bridge to exit so the on-device runner restores the interface right away.
  # Simply skipped (and unneeded) when the USB cable is already gone.
  adb shell 'for p in $(pidof eyepiece_bridge); do kill $p 2>/dev/null; done' >/dev/null 2>&1
  echo "== Done. Normal goggles interface is back. =="
}
trap cleanup EXIT INT TERM

echo "== Deploying bridge + on-device runner =="
adb push "$BRIDGE" /data/local/tmp/eyepiece_bridge >/dev/null
adb push "$RUNNER" /data/local/tmp/odji_eyepiece_run.sh >/dev/null
adb shell 'chmod 755 /data/local/tmp/eyepiece_bridge /data/local/tmp/odji_eyepiece_run.sh'

echo "== Starting on-device runner (hides GUI, runs bridge, auto-restores on exit) =="
adb shell 'nohup sh /data/local/tmp/odji_eyepiece_run.sh >/data/local/tmp/odji_eyepiece_run.out 2>&1 &'
sleep 4
adb forward tcp:42420 tcp:42420 >/dev/null

echo "== Stream running. EXIT: BACK on the goggles, Stop in the app, Ctrl-C, or unplug USB. =="
python3 "$HERE/ep_send.py" "$SCREEN"
# ep_send returns when the bridge closes the link (Back / disconnect) or on
# Ctrl-C/Stop. The on-device runner restores the interface after the bridge exits.
