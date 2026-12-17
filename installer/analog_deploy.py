#!/usr/bin/env python3
"""Cross-platform host driver for the volatile (RAM) djAI analog deploy.

Python replacement for the HOST-side orchestration of sdr/odji_analog_start.sh,
so "Test analog" / "Stop" / "Status" work on Windows (which has no /bin/sh, perl,
git, tar, ...) exactly as on macOS. Only the host loop/push logic is Python; the
goggles-side shell payloads are kept verbatim and run on the goggles via
`adb shell` (the goggles are Linux, so their own /system/bin/sh runs them).

Binaries come from installer/payload/ -- the committed, always-bundled set that
installer.py (the permanent installer) already uses -- not from sdr//mods/build,
which are dev-only build outputs absent from a shipped app.

Usage:   analog_deploy.py start [--no-ui] | stop | status
Env:     ADB           adb command, may carry a transport (e.g. "adb -t 3")
         ODJI_TOOLYA   path to the toolya binary (sets SELinux Permissive first)
         ODJI_SKIP_FW_CHECK=1   silence the firmware-version notice
"""
import os
import shlex
import subprocess
import sys
from pathlib import Path

# Repo root: this file is <repo>/installer/analog_deploy.py. In a PyInstaller
# bundle everything is unpacked under _MEIPASS; in dev it sits in the checkout.
REPO = Path(getattr(sys, "_MEIPASS", Path(__file__).resolve().parent.parent))
PAYLOAD = REPO / "installer" / "payload"

# Hide the console window Windows would otherwise flash for every adb call.
_NOWIN = {}
if sys.platform == "win32":
    _NOWIN = {"creationflags": 0x08000000}  # CREATE_NO_WINDOW


def log(msg=""):
    print(msg, flush=True)


def _adb_argv():
    raw = os.environ.get("ADB", "adb").strip() or "adb"
    # "adb -t 3" -> ["adb", "-t", "3"]; a bare path with spaces is still one arg
    # only if quoted, which shlex handles. On Windows shlex posix=False keeps
    # backslashes in paths intact.
    return shlex.split(raw, posix=(sys.platform != "win32")) or ["adb"]


ADB = _adb_argv()


def _run(argv, check=True):
    """Run a command, stream its combined output to our stdout, return rc."""
    p = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, errors="replace", **_NOWIN)
    if p.stdout:
        sys.stdout.write(p.stdout)
        sys.stdout.flush()
    if check and p.returncode != 0:
        raise SystemExit("command failed (rc=%d): %s"
                         % (p.returncode, " ".join(argv[:2])))
    return p.returncode


def sh(payload, check=True):
    """Run a goggles-side shell payload (verbatim) via `adb shell`."""
    return _run(ADB + ["shell", payload], check=check)


def sh_out(payload):
    """Capture a goggles-side command's stdout, stripped of CR/LF."""
    p = subprocess.run(ADB + ["shell", payload], stdout=subprocess.PIPE,
                       stderr=subprocess.DEVNULL, text=True,
                       errors="replace", **_NOWIN)
    return (p.stdout or "").strip()


def push(local: Path, remote: str):
    """adb push one local file to the goggles (quiet on success)."""
    p = subprocess.run(ADB + ["push", str(local), remote],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, errors="replace", **_NOWIN)
    if p.returncode != 0:
        sys.stdout.write(p.stdout or "")
        raise SystemExit("push failed: %s -> %s" % (local.name, remote))


def adb_state():
    p = subprocess.run(ADB + ["get-state"], stdout=subprocess.PIPE,
                       stderr=subprocess.DEVNULL, text=True, **_NOWIN)
    return (p.stdout or "").strip()


# ---------------------------------------------------------------------------
# SELinux Permissive via toolya (the DUML /dev/mem write su cannot do). This is
# the Python form of the former "pre_shell". Enforcing blocks the volatile
# deploy even as root, so it must run before "start". Permissive is RAM-only.
# ---------------------------------------------------------------------------
def ensure_permissive():
    toolya = os.environ.get("ODJI_TOOLYA", "").strip()
    if not toolya:
        log("[i] no toolya configured; assuming SELinux already permissive")
        return
    # Already Permissive (RAM-only, so: since the last goggles start)? Then leave
    # it: another toolya run takes the USB away from adb, and the goggles would
    # need yet another replug. getenforce sometimes says "Permission denied" on
    # these goggles, hence the sysfs fallback; anything unclear runs toolya.
    mode = sh_out("getenforce 2>/dev/null || cat /sys/fs/selinux/enforce 2>/dev/null")
    if mode in ("Permissive", "0"):
        log("[i] SELinux is already Permissive - no toolya needed")
        return
    log("[i] setting SELinux Permissive via toolya (RAM-only)...")
    subprocess.run(ADB + ["kill-server"], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, **_NOWIN)
    _run([toolya, "selinux", "permissive", "--yes"], check=False)
    subprocess.run(ADB + ["start-server"], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, **_NOWIN)
    subprocess.run(ADB + ["reconnect"], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, **_NOWIN)
    # Give the goggles a moment to re-enumerate on ADB after permissive.
    import time
    time.sleep(2)
    subprocess.run(ADB + ["wait-for-device"], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, timeout=15, **_NOWIN)
    if adb_state() != "device":
        log("[!] ADB dropped after setting SELinux Permissive (normal on these goggles).")
        log("[!] Replug the USB-C cable once, then click Test analog again.")
        raise SystemExit(7)


# ---------------------------------------------------------------------------
# status / stop / start  (host logic Python; goggles payloads verbatim)
# ---------------------------------------------------------------------------
def do_status():
    log("=== Device & Sparrow2 RF State ===")
    sh('echo "product=$(getprop ro.product.device)"; '
       '/system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh status 2>/dev/null '
       '|| echo "rf_switch not deployed"', check=False)
    log("=== s2_sdr_daemon & dji_glasses ===")
    sh("ps -A 2>/dev/null | grep -E '[s]2_sdr_daemon|[d]ji_glasses' || true", check=False)
    log("=== /data/local/tmp/odji/analog.status ===")
    sh("cat /data/local/tmp/odji/analog.status 2>/dev/null || echo '(missing)'", check=False)
    log("=== Deployed ODJI mods ===")
    sh("ls -la /data/local/tmp/odji/mods 2>/dev/null || echo '(missing)'", check=False)


def do_stop():
    log("[1/3] Stopping s2_sdr_daemon and clearing volatile UI state...")
    # picture sharing first: its WiFi (driver, hotspot, DHCP) must not outlive analog
    sh("[ -f /data/local/tmp/odji/djai_share.sh ] && "
       "/system/bin/sh /data/local/tmp/odji/djai_share.sh off >/dev/null 2>&1; true",
       check=False)
    sh("pkill -x s2_sdr_daemon 2>/dev/null || killall s2_sdr_daemon 2>/dev/null || true; "
       "rm -f /data/local/tmp/odji/analog-on /tmp/odji-sdr-canvas.bin /tmp/odji-rf-popup.txt",
       check=False)
    log("[2/3] Reverting Sparrow2 to stock DJI O4 digital RF (HW reset wipes RAM)...")
    sh('if [ -x /data/local/tmp/odji/s2_rf_switch.sh ]; then '
       '/system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh revert; '
       'else setprop dji.sdrs_agent_service 0; '
       'echo 0 > /sys/class/gpio/gpio0/value 2>/dev/null || true; sleep 0.3; '
       'echo 1 > /sys/class/gpio/gpio0/value 2>/dev/null || true; sleep 0.5; '
       'setprop dji.sdrs_agent_service 1; fi', check=False)
    log("[3/3] Restoring stock dji_glasses UI...")
    sh('pkill -x dji_glasses 2>/dev/null || true; setprop dji.glasses_service 0; '
       'sleep 0.5; setprop dji.glasses_service 1', check=False)
    log("Done. Restored 100% stock DJI O4 digital RF and stock UI (zero persistent changes).")


# Goggles-side payload: one-time wallpaper config rewrite. Verbatim from the .sh.
_BG_CONF_PAYLOAD = r'''
        STATE_DIR="/data/local/tmp/odji"
        for old_bg in "$STATE_DIR/bg"/*.jpg; do
            [ -f "$old_bg" ] || continue
            case "$(basename "$old_bg")" in
                analg3n_*|*_topo.jpg|*_topo_clean.jpg|*_obsidian.jpg|*_radar.jpg|*_night_grid.jpg|*_carbon.jpg|*_horizon.jpg)
                    rm -f "$old_bg" 2>/dev/null || true
                    ;;
            esac
        done
        if [ -f "$STATE_DIR/bg/djai_sharkskin.jpg" ]; then
            if [ ! -f "$STATE_DIR/bg.conf" ]; then
                printf "home=%s/bg/djai_sharkskin.jpg\nidle=stock\n" "$STATE_DIR" > "$STATE_DIR/bg.conf"
            else
                HOME_VAL="$(grep "^home=" "$STATE_DIR/bg.conf" 2>/dev/null | head -n 1 | cut -d= -f2- || true)"
                IDLE_VAL="$(grep "^idle=" "$STATE_DIR/bg.conf" 2>/dev/null | head -n 1 | cut -d= -f2- || true)"
                [ -n "$IDLE_VAL" ] || IDLE_VAL="stock"
                REWRITE_BG=0
                if [ "$HOME_VAL" != "stock" ] && [ -n "$HOME_VAL" ] && [ ! -f "$HOME_VAL" ]; then
                    HOME_VAL="$STATE_DIR/bg/djai_sharkskin.jpg"
                    REWRITE_BG=1
                elif ! grep -q "^bg_rev=1$" "$STATE_DIR/analog.conf" 2>/dev/null && [ "$HOME_VAL" = "stock" ]; then
                    HOME_VAL="$STATE_DIR/bg/djai_sharkskin.jpg"
                    REWRITE_BG=1
                fi
                if [ "$IDLE_VAL" != "stock" ] && [ ! -f "$IDLE_VAL" ]; then
                    IDLE_VAL="stock"
                    REWRITE_BG=1
                fi
                if [ "$REWRITE_BG" = "1" ]; then
                    printf "home=%s\nidle=%s\n" "$HOME_VAL" "$IDLE_VAL" > "$STATE_DIR/bg.conf"
                fi
            fi
        fi
'''

# Goggles-side payload: start the daemon (+ one-time DVR rebrand). Verbatim.
_START_DAEMON_PAYLOAD = r'''
    pkill -x s2_sdr_daemon 2>/dev/null || killall s2_sdr_daemon 2>/dev/null || true
    rm -f /data/local/tmp/odji/DISABLED /tmp/odji-rf-popup.txt
    sleep 0.2
    for CARD in /mnt/media_rw/sdcard0/DCIM /sdcard/DCIM; do
        [ -d "$CARD/AnalG3N" ] || continue
        mkdir -p "$CARD/djAI" 2>/dev/null || true
        for f in "$CARD/AnalG3N"/AnalG3N_*.avi; do
            [ -e "$f" ] || continue
            nn="$(basename "$f" | sed "s/^AnalG3N_/djAI_/")"
            mv "$f" "$CARD/djAI/$nn" 2>/dev/null || true
        done
        rmdir "$CARD/AnalG3N" 2>/dev/null || true
    done
    nohup /data/local/tmp/s2_sdr_daemon --daemon >/data/local/tmp/odji/sdr-daemon.log 2>&1 </dev/null &
    sleep 0.8
    cat /data/local/tmp/odji/sdr-daemon.log
'''

# Goggles-side payload: launch dji_glasses with the overlay mods. Verbatim.
_START_UI_PAYLOAD = r'''
        setprop dji.glasses_service 0
        sleep 0.6
        pkill -x dji_glasses 2>/dev/null || true
        sleep 0.4
        : > /data/local/tmp/odji/preload.nohup.list
        for so in /data/local/tmp/odji/mods/*.so; do
            [ -e "$so" ] && echo "${so##*/}" >> /data/local/tmp/odji/preload.nohup.list
        done
        LD_PRELOAD=/data/local/tmp/odji/mods/mod_display_hook.so:/data/local/tmp/odji/mods/mod_input_guard.so:/data/local/tmp/odji/mods/mod_sounds.so:/data/local/tmp/odji/mods/mod_background.so:/data/local/tmp/odji/libodji_loader.so \
        ODJI_MODS_DIR=/data/local/tmp/odji/mods \
        ODJI_STATE_DIR=/data/local/tmp/odji \
        nohup /system/bin/dji_glasses -g -f >/data/local/tmp/odji/ui.log 2>&1 </dev/null &
        sleep 2
        ps -A | grep "[d]ji_glasses" || true
        tail -n 12 /data/local/tmp/odji/loader.log 2>/dev/null || true
'''

_SESSION_READY_BANNER = r'''
=== djAI Standalone Session Ready (100% Volatile RAM-Only | Based on OpenDJI) ===
Controls directly on the goggles (no PC needed):
  - Status -> Switch Aircraft -> "Analog FPV"
      Native DJI Switch Aircraft entry! Loads volatile Analog RX image with
      "SETTING UP ANALOG RF..." popup and opens live full-screen Analog FPV.
      Selecting any DJI aircraft reverts automatically to stock DJI O4!
  - Hold Stick UP (~0.7 s)
      Opens the djAI DJI Native Cascade menu (pure 4-button navigation).
  - Short-press BACK in live Analog view
      Cancels Analog source -> restores stock DJI O4 digital RF.
  - Rebooting the goggles
      Automatically wipes everything & boots 100% stock DJI O4.
'''

# The modules pushed to the goggles' mods dir (payload/mods/*.so). mod_menu_inject
# is N3-only and not in the shipped payload; it is removed on the goggles below.
_MODS = ["mod_display_hook.so", "mod_input_guard.so", "mod_switch_aircraft.so",
         "mod_analog_menu.so", "mod_sdr_view.so", "mod_sounds.so",
         "mod_background.so", "mod_cal_hide.so"]


def do_start(with_ui=True):
    # Preflight: the shipped payload must carry the goggles binaries.
    required = ["s2_usb3_ctl", "s2_sdr_daemon", "s2_rf_switch.sh",
                "odji_ensure_live.sh", "s2_ap_hook_g3.bin", "s2_ap_hook.bin", "s2_ap_hook_tg.bin"]
    missing = [r for r in required if not (PAYLOAD / r).is_file()]
    if missing:
        log("ERROR: missing payload file(s): %s" % ", ".join(missing))
        log("(the app bundle is incomplete -- reinstall djAI)")
        raise SystemExit(1)

    ensure_permissive()

    prod = sh_out("getprop ro.product.device")
    log("[1/5] Detected goggles: %s. Checking bundled payload..." % (prod or "unknown"))

    if os.environ.get("ODJI_SKIP_FW_CHECK", "0") != "1":
        ver = sh_out("getprop ro.dji.build.version")
        if ver and ver != "10.00.67.17":
            log("[!] NOTE: goggles firmware is %s -- djAI analog is verified only on" % ver)
            log("[!] firmware 01.00.1600 (10.00.67.17). On other builds the deploy or the")
            log("[!] 'Analog RF Setup' may fail. If it does, update to 01.00.1600 via")
            log("[!] 'DJI Assistant 2'. (RAM-only -- reboot restores stock.)")

    log("[2/5] Deploying standalone SDR engine + volatile RF switcher to /data/local/tmp/odji/...")
    sh("mkdir -p /data/local/tmp/odji/mods /data/local/tmp/odji/themes /data/local/tmp/odji/bg")
    push(PAYLOAD / "s2_usb3_ctl", "/data/local/tmp/s2_usb3_ctl")
    push(PAYLOAD / "s2_sdr_daemon", "/data/local/tmp/s2_sdr_daemon")
    push(PAYLOAD / "s2_rf_switch.sh", "/data/local/tmp/odji/s2_rf_switch.sh")
    push(PAYLOAD / "odji_ensure_live.sh", "/data/local/tmp/odji/odji_ensure_live.sh")
    push(PAYLOAD / "s2_ap_hook_g3.bin", "/data/local/tmp/odji/s2_ap_hook_g3.bin")
    push(PAYLOAD / "s2_ap_hook.bin", "/data/local/tmp/odji/s2_ap_hook.bin")
    # the four-antenna hook, the default on Goggles 3 (s2_rf_switch.sh)
    push(PAYLOAD / "s2_ap_hook_tg.bin", "/data/local/tmp/odji/s2_ap_hook_tg.bin")
    sh("chmod +x /data/local/tmp/s2_usb3_ctl /data/local/tmp/s2_sdr_daemon "
       "/data/local/tmp/odji/s2_rf_switch.sh /data/local/tmp/odji/odji_ensure_live.sh")

    log("[3/5] Deploying ODJI UI mods (zero /vendor writes)...")
    loader = PAYLOAD / "libodji_loader.so"
    if loader.is_file():
        push(loader, "/data/local/tmp/odji/libodji_loader.so")
    for mod in _MODS:
        src = PAYLOAD / "mods" / mod
        if src.is_file():
            push(src, "/data/local/tmp/odji/mods/%s" % mod)
        else:
            log("  note: %s not in payload (skipping)" % mod)
    # mod_menu_inject is N3-only and not shipped -> ensure it is not present.
    inject = PAYLOAD / "mods" / "mod_menu_inject.so"
    if prod == "e3t_zv300" and inject.is_file():
        push(inject, "/data/local/tmp/odji/mods/mod_menu_inject.so")
        sh("touch /data/local/tmp/odji/menu-inject-on", check=False)
    else:
        sh("rm -f /data/local/tmp/odji/mods/mod_menu_inject.so "
           "/data/local/tmp/odji/menu-inject-on", check=False)
    # Sharing the picture (menu: Video > Share my picture): the picture server and
    # the switch that starts it (through the cable, own WiFi, or a WiFi it joins).
    cast, share = PAYLOAD / "djai_cast", PAYLOAD / "djai_share.sh"
    if cast.is_file() and share.is_file():
        push(cast, "/data/local/tmp/odji/djai_cast")
        push(share, "/data/local/tmp/odji/djai_share.sh")
        sh("chmod 755 /data/local/tmp/odji/djai_cast /data/local/tmp/odji/djai_share.sh")
    else:
        log("  note: djai_cast not in payload (skipping picture sharing)")

    themes = PAYLOAD / "themes"
    if themes.is_dir():
        for t in sorted(themes.iterdir()):
            push(t, "/data/local/tmp/odji/themes/") if t.is_file() \
                else _push_tree(t, "/data/local/tmp/odji/themes/%s" % t.name)
    walls = PAYLOAD / "bg"
    if walls.is_dir():
        # *.jpg for the DJI home screen; *.rgb, the same pictures as raw pixels,
        # for the djAI menu, which lays them under itself (without: plain dark)
        for w in sorted(walls.glob("*.jpg")) + sorted(walls.glob("*.rgb")):
            push(w, "/data/local/tmp/odji/bg/")
        sh(_BG_CONF_PAYLOAD, check=False)

    log("[4/5] Starting standalone s2_sdr_daemon (and volatile UI overlay if enabled)...")
    sh(_START_DAEMON_PAYLOAD, check=False)

    if with_ui:
        log("      Launching volatile dji_glasses with Analog Source overlay...")
        sh(_START_UI_PAYLOAD, check=False)

    log("[5/5] Ensuring analog live pipeline...")
    sh("/system/bin/sh /data/local/tmp/odji/odji_ensure_live.sh", check=False)

    log(_SESSION_READY_BANNER)


def _push_tree(local_dir: Path, remote_dir: str):
    """Push a directory's files (one level) to a remote dir (themes have
    per-theme subfolders: themes/<name>/theme.json, bg.ppm)."""
    sh("mkdir -p %s" % remote_dir, check=False)
    for f in sorted(local_dir.iterdir()):
        if f.is_file():
            push(f, "%s/" % remote_dir)


def main(argv):
    if not argv:
        log("usage: analog_deploy.py start [--no-ui] | stop | status")
        return 2
    mode = argv[0]
    if mode == "status":
        do_status()
    elif mode == "stop":
        do_stop()
    elif mode == "start":
        do_start(with_ui=("--no-ui" not in argv[1:]))
    else:
        log("unknown mode: %s" % mode)
        return 1
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except SystemExit:
        raise
    except KeyboardInterrupt:
        sys.exit(130)
