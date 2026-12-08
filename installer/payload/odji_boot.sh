#!/system/bin/sh
# /vendor/odji/odji_boot.sh — Permanent Analog Source boot launcher for DJI Goggles 3
#
# Runs once per normal boot inside u:r:dji_services:s0 (triggered by /vendor/lib64/libodji_boot.so).
# Keeps Sparrow2 100% STOCK DJI O4 DIGITAL until the user chooses:
#   Status -> Switch Aircraft -> "Analog FPV"
#
# Kill switch:  adb shell 'touch /data/local/tmp/odji/DISABLED'
# Uninstall:    adb shell '/system/bin/sh /vendor/odji/uninstall.sh'

STATE_DIR="/data/local/tmp/odji"
VENDOR_DIR="/vendor/odji"
LOG="$STATE_DIR/boot.log"

mkdir -p "$STATE_DIR" 2>/dev/null || true

log() {
    printf '[odji-boot %s] %s\n' "$(date +%H:%M:%S 2>/dev/null || echo 0)" "$1" >> "$LOG" 2>/dev/null || true
}

log "=== boot start (uid=$(id -u 2>/dev/null) ctx=$(cat /proc/self/attr/current 2>/dev/null)) ==="

# 1. Never interfere in charger-only bootmode
BOOTMODE="$(cat /sys/devices/platform/soc/soc:bootmode/bootmode 2>/dev/null || echo 0)"
if [ "$BOOTMODE" = "1" ]; then
    log "charger bootmode=1 -> skipping"
    exit 0
fi

# 2. Honor kill switch
if [ -f "$STATE_DIR/DISABLED" ]; then
    log "DISABLED present -> staying 100% stock"
    exit 0
fi

# 3. Ensure writable themes directory exists (survives /data wipes)
if [ ! -d "$STATE_DIR/themes" ] && [ -d "$VENDOR_DIR/themes" ]; then
    cp -r "$VENDOR_DIR/themes" "$STATE_DIR/themes" 2>/dev/null || true
fi

# Clean any stale runtime lock/canvas/popup files from a previous session
rm -f /tmp/odji-rf-popup.txt /tmp/odji-rf-popup.tmp \
      /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-canvas.bin.tmp \
      /tmp/odji-sdr-shm.bin "$STATE_DIR/MANUAL_UI_STOP" 2>/dev/null || true

# 4. Wait until stock product_config.sh has launched dji_glasses
WAITED=0
while [ "$WAITED" -lt 45 ]; do
    if pidof dji_glasses >/dev/null 2>&1; then
        break
    fi
    sleep 1
    WAITED=$((WAITED + 1))
done

if ! pidof dji_glasses >/dev/null 2>&1; then
    log "stock dji_glasses not seen after 45s -> aborting"
    exit 0
fi

# Give stock dji_glasses + dji_sdrs_agent 2s to finish early boot init
sleep 2

# Re-check kill switch
if [ -f "$STATE_DIR/DISABLED" ]; then
    log "DISABLED appeared -> staying stock"
    exit 0
fi

# 5. Start s2_sdr_daemon in STOCK DIGITAL idle mode (zero Sparrow2 touch until Analog FPV is chosen!)
if ! pidof s2_sdr_daemon >/dev/null 2>&1; then
    log "starting $VENDOR_DIR/s2_sdr_daemon --daemon"
    "$VENDOR_DIR/s2_sdr_daemon" --daemon >"$STATE_DIR/sdr-daemon.log" 2>&1 </dev/null &
    sleep 0.5
fi

# 6. Check if dji_glasses already has libodji_loader.so loaded
GPID="$(pidof dji_glasses 2>/dev/null | cut -d' ' -f1)"
if [ -n "$GPID" ] && grep -q 'libodji_loader.so' "/proc/$GPID/maps" 2>/dev/null; then
    log "dji_glasses (pid=$GPID) already has libodji_loader.so -> done"
    exit 0
fi

# 7. Cleanly stop stock init dji_glasses and launch modded dji_glasses in native dji_services domain
log "switching dji_glasses to /vendor/odji mods..."
setprop dji.glasses_service 0
sleep 0.8
pkill -x dji_glasses 2>/dev/null || true
sleep 0.4

# Export exact stock Android /init.environ.rc environment for dji_glasses
export ANDROID_BOOTLOGO=1
export ANDROID_ROOT=/system
export ANDROID_ASSETS=/system/app
export ANDROID_DATA=/data
export ANDROID_STORAGE=/storage
export EXTERNAL_STORAGE=/sdcard
export ASEC_MOUNTPOINT=/mnt/asec
export DOWNLOAD_CACHE=/data/cache

# NOTE: mod_display_hook.so is intentionally NOT preloaded. It triggers a
# SIGSEGV in the stock McTutorial first-run state machine (runStateMachine,
# fault addr 0x7c) when the modded UI launches at boot, crash-looping back to
# the stock UI via the watchdog. Dropping it from LD_PRELOAD lets the modded UI
# boot cleanly (analog RF + menu verified on G3). Re-add once display_hook.c's
# null-surface bug during first-run is fixed.
LD_PRELOAD="$VENDOR_DIR/libodji_loader.so" \
ODJI_MODS_DIR="$VENDOR_DIR/mods" \
ODJI_STATE_DIR="$STATE_DIR" \
/system/bin/dji_glasses -g -f >"$STATE_DIR/ui.log" 2>&1 </dev/null &
UI_PID=$!
log "launched modded dji_glasses pid=$UI_PID"

# 8. Self-healing black-screen watchdog:
#    If modded dji_glasses ever exits unexpectedly, immediately restore stock DJI UI!
wait "$UI_PID"
RC=$?
if [ ! -f "$STATE_DIR/MANUAL_UI_STOP" ]; then
    log "modded dji_glasses exited (rc=$RC) -> restoring stock DJI UI!"
    setprop dji.glasses_service 1
fi
exit 0
