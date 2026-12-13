#!/system/bin/sh
# /vendor/odji/odji_boot.sh — djAI Boot Launcher for DJI Goggles 3 (based on OpenDJI)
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

# 3. Ensure writable themes & custom bg directories exist and pick up new bundled themes/wallpapers
mkdir -p "$STATE_DIR/themes" "$STATE_DIR/bg" 2>/dev/null || true
if [ -d "$VENDOR_DIR/themes" ]; then
    for td in "$VENDOR_DIR/themes"/*; do
        [ -d "$td" ] || continue
        tname="$(basename "$td")"
        if [ ! -d "$STATE_DIR/themes/$tname" ]; then
            cp -r "$td" "$STATE_DIR/themes/$tname" 2>/dev/null || true
        fi
    done
fi
# Remove superseded legacy bundled wallpapers while keeping custom user images intact
for old_bg in "$STATE_DIR/bg"/*.jpg; do
    [ -f "$old_bg" ] || continue
    case "$(basename "$old_bg")" in
        analg3n_*|*_topo.jpg|*_topo_clean.jpg|*_obsidian.jpg|*_radar.jpg|*_night_grid.jpg|*_carbon.jpg|*_horizon.jpg)
            rm -f "$old_bg" 2>/dev/null || true
            ;;
    esac
done
if [ -d "$VENDOR_DIR/bg" ]; then
    for bf in "$VENDOR_DIR/bg"/*.jpg "$VENDOR_DIR/bg"/*.rgb; do
        [ -f "$bf" ] || continue
        bname="$(basename "$bf")"
        cmp -s "$bf" "$STATE_DIR/bg/$bname" 2>/dev/null || cp "$bf" "$STATE_DIR/bg/$bname" 2>/dev/null || true
    done
fi
# Default Home Wallpaper on djAI launch: branded djAI sharkskin
# Seed on first launch, or heal a missing wallpaper path. Home and idle always show
# one of ours: the stock DJI wallpaper is no longer a choice in the menu.
if [ -f "$STATE_DIR/bg/djai_sharkskin.jpg" ]; then
    if [ ! -f "$STATE_DIR/bg.conf" ]; then
        printf 'home=%s/bg/djai_sharkskin.jpg\nidle=%s/bg/djai_sharkskin.jpg\n' "$STATE_DIR" "$STATE_DIR" > "$STATE_DIR/bg.conf" 2>/dev/null || true
    else
        HOME_VAL="$(grep '^home=' "$STATE_DIR/bg.conf" 2>/dev/null | head -n 1 | cut -d= -f2- || true)"
        IDLE_VAL="$(grep '^idle=' "$STATE_DIR/bg.conf" 2>/dev/null | head -n 1 | cut -d= -f2- || true)"
        [ -n "$IDLE_VAL" ] || IDLE_VAL="stock"
        REWRITE_BG=0
        if [ "$HOME_VAL" != "stock" ] && [ -n "$HOME_VAL" ] && [ ! -f "$HOME_VAL" ]; then
            HOME_VAL="$STATE_DIR/bg/djai_sharkskin.jpg"
            REWRITE_BG=1
        elif [ "$HOME_VAL" = "stock" ]; then
            HOME_VAL="$STATE_DIR/bg/djai_sharkskin.jpg"
            REWRITE_BG=1
        fi
        if [ "$IDLE_VAL" = "stock" ] || [ ! -f "$IDLE_VAL" ]; then
            IDLE_VAL="$STATE_DIR/bg/djai_sharkskin.jpg"
            REWRITE_BG=1
        fi
        if [ "$REWRITE_BG" = "1" ]; then
            printf 'home=%s\nidle=%s\n' "$HOME_VAL" "$IDLE_VAL" > "$STATE_DIR/bg.conf" 2>/dev/null || true
        fi
    fi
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

# One-time rebrand: move pre-rename AnalG3N recordings into the djAI DVR dir, so the
# gallery (which now lists djAI_*.avi) still finds clips made before the rename.
for CARD in /mnt/media_rw/sdcard0/DCIM /sdcard/DCIM; do
    [ -d "$CARD/AnalG3N" ] || continue
    mkdir -p "$CARD/djAI" 2>/dev/null || true
    for f in "$CARD/AnalG3N"/AnalG3N_*.avi; do
        [ -e "$f" ] || continue
        nn="$(basename "$f" | sed 's/^AnalG3N_/djAI_/')"
        mv "$f" "$CARD/djAI/$nn" 2>/dev/null || true
    done
    rmdir "$CARD/AnalG3N" 2>/dev/null || true
done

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

# Preload interposing mods (exact same /vendor/odji/mods path as ODJI_MODS_DIR
# so Bionic deduplicates dlopen). mod_display_hook.so v0.2.0 lazy-resolves
# duss_hal_display_push_frame and guards NULL surfaces, fixing the prior
# McTutorial first-run crash while giving VSync-synced menu & Night Tint pushes.
LD_PRELOAD="$VENDOR_DIR/mods/mod_display_hook.so:$VENDOR_DIR/mods/mod_input_guard.so:$VENDOR_DIR/mods/mod_sounds.so:$VENDOR_DIR/mods/mod_background.so:$VENDOR_DIR/libodji_loader.so" \
ODJI_MODS_DIR="$VENDOR_DIR/mods" \
ODJI_STATE_DIR="$STATE_DIR" \
/system/bin/dji_glasses -g -f >"$STATE_DIR/ui.log" 2>&1 </dev/null &
UI_PID=$!
log "launched modded dji_glasses pid=$UI_PID"

# 7b. Come back up in analog when the user asked for it.
#     Menu setting STARTUP = REMEMBER (startup=1) and the last session ended in
#     analog (mode=1). Default is ALWAYS DIGITAL, so nothing happens unless the
#     user switched it on. Runs beside the UI in its own subshell: whatever goes
#     wrong in here can neither block nor break the boot, and the goggles simply
#     stay in stock digital.
conf_val() { grep "^$1=" "$STATE_DIR/analog.conf" 2>/dev/null | head -n 1 | cut -d= -f2 | tr -d '\r '; }
if [ "$(conf_val startup)" = "1" ] && [ "$(conf_val mode)" = "1" ]; then
    (
        # The daemon publishes analog.status once it accepts commands.
        n=0
        while [ "$n" -lt 20 ]; do
            if pidof s2_sdr_daemon >/dev/null 2>&1 && [ -f "$STATE_DIR/analog.status" ]; then
                break
            fi
            sleep 1
            n=$((n + 1))
        done
        # Let the UI finish its first screens before the radio changes hands.
        sleep 6
        [ -f "$STATE_DIR/DISABLED" ] && exit 0
        pidof s2_sdr_daemon >/dev/null 2>&1 || exit 0
        kill -0 "$UI_PID" 2>/dev/null || exit 0
        log "startup=REMEMBER, last mode analog -> entering analog on the saved channel"
        echo "set-mode analog" >> "$STATE_DIR/analog.cmd"
    ) >/dev/null 2>&1 &
fi

# 8. Self-healing black-screen watchdog:
#    If modded dji_glasses ever exits unexpectedly, immediately restore stock DJI UI!
wait "$UI_PID"
RC=$?
if [ ! -f "$STATE_DIR/MANUAL_UI_STOP" ]; then
    log "modded dji_glasses exited (rc=$RC) -> restoring stock DJI UI!"
    setprop dji.glasses_service 1
fi
exit 0
