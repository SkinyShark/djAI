#!/bin/bash
# Mac-Screen live in die DJI Goggles 3 (natartos v0.1.0, fw 1000) über eyepiece.
# REIN:  dieses Skript starten.
# RAUS:  kurze BACK-Taste an der Brille  ODER  Ctrl-C hier im Terminal.
#        Beides beendet sauber UND stellt die normale Brillen-Oberfläche wieder her.
# Voraussetzung: Root-ADB + SELinux permissive (toolya-Session), eyepiece_bridge gebaut.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
BRIDGE="$HERE/eyepiece_bridge"
SCREEN="${1:-3:none}"

gui_hide() {
  adb shell 'echo "setparam,vop=0,plane=5,blend=1-0-2-0-0-0" > /proc/display/testcmd
             echo "setparam,vop=0,plane=6,blend=1-0-1-0-0-0" > /proc/display/testcmd'
}
gui_restore() {
  adb shell 'echo "setparam,vop=0,plane=5,blend=1-P-2-0-0-0" > /proc/display/testcmd
             echo "setparam,vop=0,plane=6,blend=1-P-1-0-0-0" > /proc/display/testcmd'
}
cleanup() {
  echo; echo "== Beenden: Bridge stoppen + GUI wiederherstellen =="
  adb shell 'for p in $(pidof eyepiece_bridge); do kill $p 2>/dev/null; done' 2>/dev/null
  gui_restore
  echo "== Normale Brillen-Oberfläche ist wieder da. =="
}
trap cleanup EXIT INT TERM

echo "== Bridge deployen & starten (VIDEO0-Plane, Back-Exit) =="
adb push "$BRIDGE" /data/local/tmp/eyepiece_bridge >/dev/null
adb shell 'chmod 755 /data/local/tmp/eyepiece_bridge
           for p in $(pidof eyepiece_bridge); do kill $p 2>/dev/null; done'
sleep 1
adb forward tcp:42420 tcp:42420 >/dev/null
adb shell 'rm -f /data/local/tmp/eyepiece.log
           EYEPIECE_DISP_TS=now nohup /data/local/tmp/eyepiece_bridge -H -b -l /data/local/tmp/eyepiece.log >/dev/null 2>&1 &'
sleep 2

echo "== GUI transparent schalten =="
gui_hide

echo "== Stream läuft (100 fps). RAUS: BACK an der Brille oder Ctrl-C hier. =="
python3 "$HERE/ep_send.py" "$SCREEN"
# ep_send endet, wenn die Bridge die Verbindung schliesst (Back) oder bei Ctrl-C
# -> trap cleanup räumt auf.
