#!/system/bin/sh
# Device-side eyepiece runner — runs ON the goggles.
#
# The point: the GUI restore happens here, on the device, right after the bridge
# exits — for ANY reason. So the goggles heal themselves even when the PC can no
# longer reach them (USB-C unplugged): the bridge exits on client disconnect
# (-1), and the next line below brings the normal interface back. No adb needed.
#
# Exit paths, all handled:
#   - short BACK on the goggles        -> bridge exits (-b)  -> restore
#   - Stop in the app / Ctrl-C on PC   -> client gone        -> bridge exits (-1) -> restore
#   - USB-C unplugged                  -> client gone        -> bridge exits (-1) -> restore
BRIDGE=/data/local/tmp/eyepiece_bridge
LOG=/data/local/tmp/eyepiece.log

gui_hide() {
    echo "setparam,vop=0,plane=5,blend=1-0-2-0-0-0" > /proc/display/testcmd
    echo "setparam,vop=0,plane=6,blend=1-0-1-0-0-0" > /proc/display/testcmd
}
gui_restore() {
    echo "setparam,vop=0,plane=5,blend=1-P-2-0-0-0" > /proc/display/testcmd
    echo "setparam,vop=0,plane=6,blend=1-P-1-0-0-0" > /proc/display/testcmd
}

# never leave an old bridge behind
for p in $(pidof eyepiece_bridge); do kill "$p" 2>/dev/null; done
sleep 1

rm -f "$LOG" 2>/dev/null
# Start the bridge FIRST and let it initialise its fb_shared overlay, THEN hide
# the GUI planes -- doing it the other way round makes the first client drop
# immediately. -H no head-tracking, -b exit on Back, -1 exit when client gone.
EYEPIECE_DISP_TS=now "$BRIDGE" -H -b -1 -l "$LOG" &
BPID=$!
sleep 2
gui_hide
touch /tmp/djai-screen-on          # the djAI menu waits for this, then gets out of the way
wait "$BPID"
# bridge has exited (Back / disconnect / unplug) -> always restore the interface.
rm -f /tmp/djai-screen-on
gui_restore
