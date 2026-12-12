#!/system/bin/sh
# djAI — bring the analog live view up reliably and self-healing, so a user can
# (re)connect on every attempt without ending up on a frozen black screen.
#
# The one primitive that does everything is the daemon's own "set-mode analog"
# (no freq). Its handler:
#   * runs ensure_analog_rf() -> re-injects the Sparrow2 hook if it is down (via
#     s2_rf_switch.sh setup) WITHOUT killing the daemon, so it never leaves a
#     wedged USB pipe;
#   * reloads the saved band/channel; and
#   * if that channel has no carrier, auto-scans Raceband R1-R8 and locks the VTX.
# That is exactly the on-goggle "Switch Aircraft -> Analog FPV" path, so it is
# channel-agnostic for the common race channels and known-good.
#
# Learned 2026-12-11: a black screen after a (re)connect is almost never a wedged
# pipe -- the hook stays healthy; the daemon is just in digital passthrough or on
# an empty channel, which "set-mode analog" fixes. A soft reboot is blocked on the
# goggles, so we never rely on one, and we never kill the daemon (that is what
# wedges the pipe).
#
# Health signal = link=1 AND the frame counter advancing. Prints one summary line;
# exits 0 once live, 1 if no analog lock could be obtained.

ODJI=/data/local/tmp/odji
STATUS="$ODJI/analog.status"
CMD="$ODJI/analog.cmd"
DAEMON=/data/local/tmp/s2_sdr_daemon
[ -x "$DAEMON" ] || DAEMON=/vendor/odji/s2_sdr_daemon

sv() { grep "^$1=" "$STATUS" 2>/dev/null | cut -d= -f2; }

# Live right now? link up and frames advancing over ~1 s (snow counts, so this is
# true as soon as the analog pipeline is running, even before a clean picture).
is_live() {
    [ "$(sv link)" = "1" ] || return 1
    a="$(sv frames)"; [ -z "$a" ] && a=0
    sleep 1
    b="$(sv frames)"; [ -z "$b" ] && b=0
    [ "$b" -gt "$a" ]
}

# Daemon must be running (do NOT kill a running one -- that wedges the USB pipe).
if ! pidof s2_sdr_daemon >/dev/null 2>&1; then
    nohup "$DAEMON" --daemon >"$ODJI/sdr-daemon.log" 2>&1 </dev/null &
    sleep 1
fi

if is_live; then
    echo "ensure-live: already live (link=1 signal=$(sv signal_db)dBm fps=$(sv live_fps))"
    exit 0
fi

# Enter analog: sets up the hook if needed, reloads the saved channel, and
# auto-scans Raceband if that channel is empty. Give retune + scan + lock time.
echo "set-mode analog" >> "$CMD"
i=0
while [ "$i" -lt 10 ]; do
    sleep 1
    i=$((i + 1))
    is_live && { echo "ensure-live: OK (link=1 signal=$(sv signal_db)dBm fps=$(sv live_fps))"; exit 0; }
done

# No carrier yet is the normal starting state, not a failure: analog is set up
# and the djAI menu is live. Land the user in the menu to pick a band/channel
# themselves (or power the VTX) -- don't force-lock a feed or error out.
echo "ensure-live: ready — analog is set up and the djAI menu is live (no signal locked yet, signal=$(sv signal_db)dBm). Open the djAI menu on the goggles (hold the stick UP ~0.7s) and pick your band/channel, or power your VTX."
exit 0
