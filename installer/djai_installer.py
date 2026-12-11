#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
djAI Installer — one-window, button-driven front-end for the djAI analog-FPV
mod on the DJI Goggles 3.

It does not reimplement any install logic: it drives the proven command-line
installer (installer.py) and the RAM test launcher (sdr/odji_analog_start.sh)
as subprocesses, streams their output live, and — this is the point — turns
every situation we hit during development into a plain instruction:

    "click this button", or "unplug/replug the USB-C cable", or "reboot the
    goggles", and then "try again".

Every known error is mapped to the exact recovery step, so the user only ever
clicks a button or does one physical action. No terminal, no flags to remember.

Run:            python3 installer/djai_installer.py
Host self-test: python3 installer/djai_installer.py --demo   (no goggles needed)

Pure Python standard library (Tkinter). No pip packages required for the GUI
itself. (installer.py may still want pyusb for the first ADB-enable over DUML;
if it is missing the GUI says so with a one-line fix.)
"""

import os
import sys
import threading
import queue
import subprocess
import shutil
import time
from pathlib import Path

# ----------------------------------------------------------------------------
# Paths — the GUI lives in <repo>/installer/, scripts are siblings / one up.
# ----------------------------------------------------------------------------
HERE = Path(__file__).resolve().parent
REPO = HERE.parent
INSTALLER_PY = HERE / "installer.py"
RAM_SCRIPT = REPO / "sdr" / "odji_analog_start.sh"
ASSETS = HERE / "assets"

DEMO = "--demo" in sys.argv[1:]

# A .app launched from Finder (the Desktop icon) inherits a minimal PATH that
# does NOT include Homebrew — so ffmpeg/ffplay/adb would look "missing" even
# when installed. Put the usual tool locations on PATH up front, for both the
# shutil.which() checks and every subprocess we launch.
_extra_path = ["/opt/homebrew/bin", "/opt/homebrew/sbin",
               "/usr/local/bin", "/usr/local/sbin",
               str(Path.home() / ".local" / "bin"), "/usr/bin", "/bin"]
_cur = os.environ.get("PATH", "").split(os.pathsep)
os.environ["PATH"] = os.pathsep.join(
    [d for d in _extra_path if os.path.isdir(d) and d not in _cur] + _cur)

# ----------------------------------------------------------------------------
# djAI palette (same teal family as the home wallpaper / theme).
# ----------------------------------------------------------------------------
C_BG      = "#0a181d"   # window background (deep teal-black)
C_PANEL   = "#142d35"   # cards / log background
C_PANEL2  = "#1d3c45"   # raised panel (buttons)
C_ACCENT  = "#5fcfe6"   # djAI cyan (brighter for contrast)
C_ACCENT2 = "#3a9fb8"   # darker cyan (hover/pressed)
C_TEXT    = "#f1fbfd"   # primary text (near-white, high contrast)
C_MUTED   = "#b7d8de"   # secondary text (readable, not dim)
C_OK      = "#57c77f"   # success green
C_WARN    = "#e8b857"   # warning amber
C_ERR     = "#e3736b"   # error red
C_ACTION  = "#f0c040"   # the "do this now" highlight

# ----------------------------------------------------------------------------
# Recovery cards — each known situation maps to ONE clear instruction.
# A card: title, body lines, highlight colour, and the buttons it offers.
# Buttons are (label, action-key); the GUI knows how to run each action-key.
# ----------------------------------------------------------------------------
def card(title, body, color=C_ACTION, buttons=(("Try again", "retry"),)):
    return {"title": title, "body": body, "color": color, "buttons": list(buttons)}

# Patterns matched (case-insensitive substring) against a finished step's
# combined stdout+stderr, in order. First hit wins. These encode every failure
# mode we actually hit bringing the goggles up.
ERROR_PATTERNS = [
    # --- USB / ADB link dropped -------------------------------------------
    ("no devices", card(
        "USB connection lost",
        ["The goggles aren't responding over ADB.",
         "",
         "1. Turn the goggles ON (the display must be on — not standby).",
         "2. UNPLUG and REPLUG the USB-C DATA cable once (a real data cable,",
         "   not just a charging cable).",
         "3. Then click \"Cable replugged → try again\" below."],
        buttons=(("Cable replugged → try again", "retry"),))),
    ("device not found", card(
        "USB connection lost",
        ["No device found.",
         "",
         "Replug the USB-C data cable, the goggles must be on, then try again."],
        buttons=(("Cable replugged → try again", "retry"),))),
    ("offline", card(
        "Goggles \"offline\"",
        ["ADB sees the goggles but can't talk to them (standby / USB stuck).",
         "",
         "Replug the USB-C cable once, then try again."],
        buttons=(("Cable replugged → try again", "retry"),))),
    ("waiting for dji", card(
        "Goggles not in data mode",
        ["The goggles aren't coming through over USB (DUML/ADB).",
         "",
         "Typical after a permissive poke: the USB \"sticks\".",
         "→ Unplug and replug the goggles' USB cable once, then try again."],
        color=C_WARN, buttons=(("Cable replugged → try again", "retry"),))),

    # --- DUML / first-time ADB enable -------------------------------------
    ("winusb", card(
        "Windows driver missing",
        ["For the very first ADB start over DUML, Windows needs the",
         "WinUSB driver for device 2ca3:0020.",
         "",
         "Use \"Zadig\" to set the WinUSB driver on 2ca3:0020, then try again."],
        color=C_WARN)),
    ("no backend", card(
        "libusb/pyusb missing",
        ["The first ADB start over DUML needs pyusb + libusb.",
         "",
         "Fix:  pip3 install pyusb      (macOS also: brew install libusb)",
         "Then try again. (If ADB is already active, you can skip DUML.)"],
        color=C_WARN)),
    ("pyusb", card(
        "pyusb missing",
        ["Fix:  pip3 install pyusb   (macOS: also brew install libusb)",
         "Then try again."],
        color=C_WARN)),

    # --- SELinux / toolya --------------------------------------------------
    ("did not take", card(
        "SELinux poke didn't take",
        ["This happens sometimes on the 1st attempt (KASLR).",
         "",
         "Just try again — the 2nd attempt almost always works."],
        color=C_WARN)),
    ("toolya not found", card(
        "toolya not found",
        ["Automatic SELinux permissive needs \"toolya\".",
         "",
         "Set the ODJI_TOOLYA environment variable to the path to toolya,",
         "or boot the goggles already in permissive mode. Then try again."],
        color=C_WARN)),
    ("enforcing", card(
        "SELinux still \"Enforcing\"",
        ["Permissive hasn't been set yet.",
         "",
         "Try again (the 2nd toolya attempt usually takes)."],
        color=C_WARN)),

    # --- video tools (ffmpeg / live stream) --------------------------------
    ("command not found", card(
        "ffmpeg/ffplay missing",
        ["The live view and video import need ffmpeg (with",
         "ffplay).",
         "",
         "  macOS:          brew install ffmpeg",
         "  Windows:        https://ffmpeg.org/download.html  (ffmpeg.exe in PATH)",
         "  Debian/Ubuntu:  sudo apt install ffmpeg",
         "Then try again."],
        color=C_WARN)),
    ("no such file or directory", card(
        "No live view / no recordings",
        ["There's no analog video running on the goggles right now (or there",
         "are no recordings yet).",
         "",
         "Start \"2  Test analog\" first (or put the goggles into analog",
         "mode), then try again."],
        color=C_WARN)),
]

# USBError at the 0x65 enable step is NOT a failure — it's the success signal
# (the device re-enumerates). We surface it as reassurance if it appears.
REASSURE = ("usberror", "A brief USB error/reconnect here is NORMAL — "
                        "that's the success signal. Wait a moment.")

# ----------------------------------------------------------------------------
# Steps — the buttons the user actually clicks.
# cmd is a list; {PY}/{INST}/{RAM} are filled in. success_markers confirm a
# good run; on_success is the card shown afterwards (incl. physical steps).
# ----------------------------------------------------------------------------
PY = sys.executable or "python3"

# Auto-preflight for the video features: make sure the goggles are reachable over
# ADB first. After a reboot ADB is off (DJI resets it every boot), so a feature
# would otherwise fail; instead we enable ADB over DUML automatically, then run
# the feature. If the goggles can't be reached, this exits non-zero and the GUI
# shows the usual replug/retry card (and the watchdog guarantees no hang).
ENSURE_ADB = (
    'if [ "$(adb get-state 2>/dev/null)" != "device" ]; then '
    'echo "[i] Goggles not on ADB yet - enabling over DUML..."; '
    'perl -e "alarm 90; exec @ARGV" {PY} installer/installer.py --status --yes; fi; '
    'adb get-state >/dev/null 2>&1 || { '
    'echo "[!] Goggles not reachable over ADB. Wake them and replug USB-C."; '
    'exit 1; }'
)

STEPS = {
    "auto_connect": {
        "label": "▶  Start analog (guided)  —  djAI onto the goggles",
        "needs_toolya": True,
        "seq": [
            "perl -e 'alarm 130; exec @ARGV' {PY} installer/installer.py --status --yes",
            'adb kill-server >/dev/null 2>&1; "{TOOLYA}" selinux permissive --yes; '
            'adb start-server >/dev/null 2>&1; sleep 2',
        ],
        "success": ["permissive"],
        "on_success": card(
            "ADB + permissive set — now replug USB once",
            ["SELinux is now permissive. On these goggles the USB \"sticks\"",
             "once after this step — that's normal, not an error.",
             "",
             "→ Briefly unplug the goggles' USB cable and plug it back in,",
             "   then click \"Next: start djAI\" below."],
            color=C_ACTION, buttons=(("Next: start djAI", "auto_deploy"),
                                     ("Cancel", "dismiss"))),
    },
    "auto_deploy": {
        "label": "(internal) djAI into RAM after replug",
        "seq": [
            "perl -e 'alarm 130; exec @ARGV' {PY} installer/installer.py --status --yes",
            "/bin/sh sdr/odji_analog_start.sh",
        ],
        "success": ["session ready", "ready"],
        "on_success": card(
            "djAI is running (RAM)",
            ["Rename, player + gallery are now on the goggles — RAM-only,",
             "no reboot. Set the analog source in the djAI menu.",
             "",
             "After a goggles restart everything is back to stock."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "status": {
        "label": "1  Connect & status",
        "desc":  "Connect the goggles over USB-C, enable ADB, show the state.",
        "cmd":   [PY, str(INSTALLER_PY), "--status", "--yes"],
        "success": ["status", "firmware", "rf-state", "stock", "installed"],
        "on_success": card(
            "Connected",
            ["Status updated above. Continue with \"Test analog\" (no risk)",
             "or \"Install djAI\" (permanent)."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "ramtest": {
        "label": "2  Test analog  (RAM, no reboot)",
        "desc":  "Load djAI into RAM only. Nothing is written permanently.",
        "cmd":   ["/bin/sh", str(RAM_SCRIPT)],
        "success": ["session ready", "ready"],
        "on_success": card(
            "djAI is running (RAM)",
            ["Set the analog source in the djAI menu and test everything.",
             "",
             "Note: this does NOT survive a restart. For a permanent install,",
             "click \"Install djAI\" afterwards."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "install": {
        "label": "3  Install djAI  (permanent)",
        "desc":  "Write permanently to /vendor. Survives a restart.",
        "cmd":   [PY, str(INSTALLER_PY), "--yes"],
        "success": ["installation complete", "installed", "success"],
        "on_success": card(
            "Installed — now restart",
            ["djAI is permanently installed.",
             "",
             "NOW RESTART THE GOGGLES:",
             "  • \"Restart\" in the goggles menu, OR",
             "  • hold the power button until fully off, then on again.",
             "",
             "After the restart, djAI starts by itself."],
            color=C_ACTION, buttons=(("Goggles restarted", "status"),
                                     ("Later", "dismiss"))),
    },
    "reinstall": {
        "label": "Repair / reinstall",
        "desc":  "Cleanly reset files, SELinux and crash protection.",
        "cmd":   [PY, str(INSTALLER_PY), "--reinstall", "--yes"],
        "success": ["complete", "installed", "success", "repair"],
        "on_success": card(
            "Repaired — restart",
            ["Done. Restart the goggles once (menu or hold power)."],
            color=C_ACTION, buttons=(("Goggles restarted", "status"),
                                     ("Later", "dismiss"))),
    },
    "uninstall": {
        "label": "Uninstall  (100% stock)",
        "desc":  "Remove djAI, restore the original /vendor.",
        "cmd":   [PY, str(INSTALLER_PY), "--uninstall", "--yes"],
        "success": ["stock", "restored", "uninstall", "complete"],
        "on_success": card(
            "Uninstalled — restart",
            ["Original restored. Restart the goggles once,",
             "then it's back to 100% stock."],
            color=C_ACTION, buttons=(("Goggles restarted", "status"),
                                     ("Later", "dismiss"))),
    },

    # ---- Video out / in (next to the install buttons) ---------------------
    "video_live": {
        "label": "Watch video live   (goggles → PC)",
        "desc":  "Mirrors the real goggle display to the computer — DJI O4 "
                 "(digital) as well as analog, incl. menus.",
        "needs": ["ffplay"],
        "pre_shell": ENSURE_ADB,
        # Mirror the goggles' DISPLAY through mod_display_hook.so's AG3N stream
        # (tools/g3_mirror.py), so it shows whatever is on screen: stock DJI O4
        # digital OR analog OR menus. Deliberately NOT ensure-live / live.mjpg
        # here: that path is analog-daemon-only and would force 'set-mode analog',
        # kicking an O4 flight out of digital. g3_mirror opens its own GPU ffplay
        # window and restores the goggles' auto-sleep on quit (Q / close window).
        # Local port 15900, not the default 5900: on macOS 5900 is taken by the
        # built-in Screen Sharing / VNC, which makes `adb forward` fail to bind.
        "shell":      '{PY} tools/g3_mirror.py --port 15900',
        "trust_rc": True,
        "end_is_success": True,
        "success": [],
        "on_success": card(
            "Live view ended",
            ["The mirror window was closed; the goggles keep running normally.",
             "It shows the real goggle screen — O4 digital as well as analog."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "video_pull": {
        "label": "Get recordings   (goggles → PC)",
        "desc":  "Fetch DVR clips as djAI_*.mp4 or djAI_*.avi into a \"djAI_<date>\" folder.",
        "pick": "dir",
        "pre_shell": ENSURE_ADB,
        # Pull each clip INDIVIDUALLY straight to its final djAI_NNNN name. We do
        # NOT 'adb pull <dir>' because that first creates a DCIM-named subfolder
        # (AnalG3N/) on the PC and fills it over ~hundreds of MB before any rename
        # could run -- so the user would see an AnalG3N folder appear mid-download.
        # Listing + per-file pull means no intermediate subfolder ever exists, not
        # for a second. Legacy AnalG3N_ clips get the djAI_ name on the way in.
        # {FMT} is 'avi' (keep the original MJPEG recording as-is) or 'mp4'
        # (re-encode to H.264 with ffmpeg for easy playback). For mp4 we pull to a
        # hidden temp .avi and transcode into $DST, so no stray subfolder appears.
        "shell": 'FMT="{FMT}"; [ -n "$FMT" ] || FMT=avi; '
                 'DST="{PICK}/djAI_$(date +%Y-%m-%d)"; mkdir -p "$DST" && '
                 'echo "[i] Target folder: $DST  (format: $FMT)" && GOT=0; '
                 'for SRC in /mnt/media_rw/sdcard0/DCIM/djAI /mnt/media_rw/sdcard0/DCIM/AnalG3N '
                 '/sdcard/DCIM/djAI /sdcard/DCIM/AnalG3N; do '
                 'for name in $(adb shell ls "$SRC" 2>/dev/null | tr -d "\\r"); do '
                 'case "$name" in *.avi) '
                 'base=$(printf "%s" "$name" | sed "s/^AnalG3N_/djAI_/; s/\\.avi$//"); '
                 'if [ "$FMT" = mp4 ]; then '
                 'tmp="$DST/.$base.src.avi"; '
                 'adb pull "$SRC/$name" "$tmp" >/dev/null 2>&1 && '
                 'ffmpeg -nostdin -loglevel error -y -i "$tmp" -c:v libx264 '
                 '-preset veryfast -pix_fmt yuv420p -crf 20 "$DST/$base.mp4" >/dev/null 2>&1 && '
                 '{ GOT=1; echo "[i]   $name -> $base.mp4"; } '
                 '|| echo "[!]   $name: conversion failed"; rm -f "$tmp"; '
                 'else '
                 'adb pull "$SRC/$name" "$DST/$base.avi" >/dev/null 2>&1 && '
                 '{ GOT=1; echo "[i]   $name -> $base.avi"; }; '
                 'fi ;; esac; '
                 'done; done; '
                 'n=$(ls "$DST"/*."$FMT" 2>/dev/null | wc -l | tr -d " "); '
                 '[ "$GOT" = 1 ] && echo "[ok] $n clips as djAI_*.$FMT in $DST" '
                 '|| echo "[i] no recordings found on the goggles"',
        "success": ["[ok]", "no recordings"],
        "on_success": card(
            "Recordings fetched",
            ["The clips are in the \"djAI_<date>\" folder, as djAI_*.mp4 or",
             "djAI_*.avi — whichever format you chose."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "video_screen": {
        "label": "Computer screen to goggles  (PC → goggles, live)",
        "desc":  "Computer screen live into the goggles (eyepiece, up to 100 fps).",
        "needs": ["ffmpeg"],
        "pre_shell": ENSURE_ADB,
        "shell": "/bin/bash tools/eyepiece/eyepiece_start.sh",
        "trust_rc": True,
        "stoppable": True,
        "end_is_success": True,
        "success": [],
        "on_success": card(
            "Screen cast ended",
            ["Stream stopped, normal goggles interface restored.",
             "",
             "(Exit was via BACK on the goggles or closing the window.)",
             "Requires analog/permissive to be running — otherwise start",
             "\"Start analog (guided)\" first."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
}

GENERIC_FAIL = card(
    "That didn't work",
    ["The step ended with an error (see the log below).",
     "",
     "Most common causes & fix:",
     "  • Replug the USB-C cable once, the goggles must be on.",
     "  • If you just installed/restarted: wait 10 s, then try again.",
     "  • Still stuck? Try again — many steps take on the 2nd attempt."],
    color=C_ERR)


# ============================================================================
#  Demo backend — canned output so the whole UI + every card can be tested
#  on a laptop with no goggles attached.
# ============================================================================
DEMO_SEQUENCES = {
    "status": [
        "[i] Waiting for DJI Goggles 3 (USB-C / OTG)...",
        "error: no devices/emulators found",
    ],  # -> triggers the replug card, so the demo shows recovery first
    "status2": [
        "[i] DJI Goggles detected in USB-OTG / DUML mode (2ca3:0020)!",
        "[i] Enabling ADB root over DUML...",
        "USBError: [Errno 19] No such device  (expected at cmd 0x65)",
        "[ok] ADB root online.",
        "[i] Current DJI Goggles 3 status:",
        "RF-State: stock digital",
        "Install: STOCK (not installed)",
        "Firmware: 01.00.1600",
    ],
    "ramtest": [
        "[1/4] Pushing daemon + mods to RAM...",
        "[2/4] SELinux: Permissive",
        "[3/4] Launching modded dji_glasses...",
        "=== djAI Standalone Session Ready (RAM-Only) ===",
    ],
    "install": [
        "[i] Setting SELinux Permissive via toolya...",
        "[!] toolya: devmem poke did not take (retry).",
    ],
    "install2": [
        "[i] Setting SELinux Permissive via toolya...",
        "[ok] SELinux confirmed Permissive.",
        "[i] Backup created.",
        "[i] Writing /vendor/odji ...",
        "[ok] Installation complete.",
    ],
    "video_live": [
        "[i] g3_mirror: ADB forward 127.0.0.1:5900 -> AG3N display stream.",
        "[i] ffplay window opened — goggle display (O4/analog) running...",
        "[i] Window closed, proximity auto-sleep restored.",
    ],
    "video_pull": [
        "[i] Target folder: ~/Desktop/djAI_2026-12-11",
        "/djAI/: 12 files pulled, 0 skipped. 41.2 MB/s (19360042 bytes in 0.4s)",
        "[ok] Recordings in ~/Desktop/djAI_2026-12-11",
    ],
    "video_screen": [
        "== deploy & start eyepiece_bridge ==",
        "[ep] STREAM sent  1920 1080 100",
        "== Stream running. EXIT: BACK on the goggles, or close the window. ==",
        "== Normal goggles interface restored. ==",
    ],
    "auto_connect": [
        "[i] DJI Goggles detected in DUML mode (2ca3:0020)!",
        "[ok] ADB root shell active!",
        "[i] SELinux permissive via toolya ...",
        "SELinux: Permissive",
    ],
    "auto_deploy": [
        "[i] ADB re-check after replug ...",
        "[ok] ADB root shell active!",
        "[1/4] Pushing daemon + mods to RAM...",
        "=== djAI Standalone Session Ready (RAM-Only) ===",
    ],
}
_demo_toggle = {"status": False, "install": False}


def demo_output(step_key):
    """Yield canned lines for a step; alternate first/second run to show
    the recovery path then the success path."""
    if step_key == "status":
        first = not _demo_toggle["status"]
        _demo_toggle["status"] = True
        seq = DEMO_SEQUENCES["status"] if first else DEMO_SEQUENCES["status2"]
    elif step_key in ("install", "reinstall", "uninstall"):
        first = not _demo_toggle["install"]
        _demo_toggle["install"] = True
        seq = DEMO_SEQUENCES["install"] if first else DEMO_SEQUENCES["install2"]
    else:
        seq = DEMO_SEQUENCES.get(step_key, ["[demo] (nothing to do)"])
    for ln in seq:
        yield ln
        time.sleep(0.25)


# ============================================================================
#  GUI
# ============================================================================
def classify(step_key, output, rc=0):
    """Return (ok, card) for a finished step based on its output + exit code."""
    low = output.lower()
    for pat, c in ERROR_PATTERNS:
        if pat in low:
            return (False, c)
    step = STEPS.get(step_key, {})
    if step.get("trust_rc"):
        # Tools with little parseable output (ffplay window, ffmpeg+push):
        # trust the exit code once no known error pattern matched.
        if rc == 0:
            return (True, step.get("on_success"))
        return (False, GENERIC_FAIL)
    markers = step.get("success", [])
    if any(m in low for m in markers):
        return (True, step.get("on_success"))
    # No known error, no clear success marker -> treat as failure to be safe.
    return (False, GENERIC_FAIL)


def build_gui():
    import tkinter as tk
    from tkinter import font as tkfont

    root = tk.Tk()
    root.title("djAI Installer")
    root.configure(bg=C_BG)
    root.geometry("820x840")
    root.minsize(720, 640)

    f_h1   = tkfont.Font(family="Helvetica", size=24, weight="bold")
    f_sub  = tkfont.Font(family="Helvetica", size=12)
    f_btn  = tkfont.Font(family="Helvetica", size=14, weight="bold")
    f_desc = tkfont.Font(family="Helvetica", size=11)
    f_mono = tkfont.Font(family="Menlo", size=13)
    f_card = tkfont.Font(family="Helvetica", size=13)
    f_cardt= tkfont.Font(family="Helvetica", size=16, weight="bold")
    f_chip = tkfont.Font(family="Helvetica", size=12, weight="bold")

    # shared run state
    q = queue.Queue()
    running = {"flag": False, "step": None, "buf": [], "proc": None,
               "stopped": False, "timed_out": False}

    def _step_timeout(step_key):
        """Seconds after which a step is auto-stopped so nothing hangs forever
        (e.g. goggles asleep / powered off / USB pulled). None = run until the
        user stops it (the live video tools)."""
        s = STEPS.get(step_key, {})
        if s.get("stoppable") or step_key == "video_live":
            return None           # user-ended live streams
        if step_key == "video_pull":
            return 900            # large clip pulls can be slow
        return 150                # connect / install / test: generous but bounded

    # Colour-filled clickable (tk.Button ignores bg on macOS Aqua -> use Label).
    def clickable(parent, text, fg, bg, bg_hover, cmd, font=None,
                  anchor="w", padx=16, pady=9):
        font = font or f_btn
        lbl = tk.Label(parent, text=text, font=font, fg=fg, bg=bg,
                       anchor=anchor, padx=padx, pady=pady, cursor="hand2",
                       highlightthickness=0, bd=0)
        lbl._base_fg = fg
        lbl._base_bg = bg
        lbl.bind("<Button-1>", lambda e: (None if running["flag"] else cmd()))
        lbl.bind("<Enter>", lambda e: lbl.config(bg=bg_hover))
        lbl.bind("<Leave>", lambda e: lbl.config(bg=lbl._base_bg))
        return lbl

    # ---- header: sharkskin banner (djAI wordmark) + window icon ----------
    root._imgs = {}
    try:
        root._imgs["icon"] = tk.PhotoImage(file=str(ASSETS / "djai_icon.png"))
        root.iconphoto(True, root._imgs["icon"])
    except Exception:
        pass
    head = tk.Frame(root, bg=C_BG)
    head.pack(fill="x")
    banner_ok = False
    try:
        root._imgs["banner"] = tk.PhotoImage(file=str(ASSETS / "djai_banner.png"))
        tk.Label(head, image=root._imgs["banner"], bg=C_BG, bd=0).pack(fill="x")
        banner_ok = True
    except Exception:
        pass
    if not banner_ok:
        hb = tk.Frame(head, bg=C_BG)
        hb.pack(fill="x", padx=22, pady=(18, 2))
        tk.Label(hb, text="djAI", font=f_h1, fg=C_ACCENT, bg=C_BG).pack(side="left")
    tk.Label(head, text="Installer" + ("   — DEMO" if DEMO else ""),
             font=f_sub, fg=C_MUTED, bg=C_BG).pack(anchor="w", padx=24, pady=(6, 2))

    # ---- status chips -----------------------------------------------------
    chips = tk.Frame(root, bg=C_BG)
    chips.pack(fill="x", padx=22, pady=(0, 8))
    chip_lbls = {}
    for key, txt in (("adb", "ADB: ?"), ("selinux", "SELinux: ?"),
                     ("install", "Install: ?")):
        l = tk.Label(chips, text=txt, font=f_chip, fg=C_MUTED, bg=C_PANEL2,
                     padx=12, pady=5)
        l.pack(side="left", padx=(0, 8))
        chip_lbls[key] = l

    def set_chip(key, txt, color):
        chip_lbls[key].config(text=txt, fg=color)

    # ---- action / recovery card (hidden until needed) ---------------------
    card_fr = tk.Frame(root, bg=C_PANEL, highlightthickness=2)
    card_title = tk.Label(card_fr, font=f_cardt, bg=C_PANEL, anchor="w",
                           justify="left")
    card_body = tk.Label(card_fr, font=f_card, bg=C_PANEL, fg=C_TEXT,
                         anchor="w", justify="left")
    card_btns = tk.Frame(card_fr, bg=C_PANEL)
    card_title.pack(fill="x", padx=16, pady=(12, 2))
    card_body.pack(fill="x", padx=16, pady=(0, 8))
    card_btns.pack(fill="x", padx=12, pady=(0, 12))

    def hide_card():
        card_fr.pack_forget()

    def show_card(c):
        if not c:
            hide_card(); return
        card_fr.config(highlightbackground=c["color"], highlightcolor=c["color"])
        card_title.config(text=c["title"], fg=c["color"])
        card_body.config(text="\n".join(c["body"]))
        for w in card_btns.winfo_children():
            w.destroy()
        for (label, actkey) in c["buttons"]:
            b = clickable(card_btns, label, "#06161b", c["color"], c["color"],
                          lambda a=actkey: card_action(a),
                          anchor="center", padx=18, pady=7)
            b.pack(side="left", padx=(4, 6))
        card_fr.pack(fill="x", padx=22, pady=(4, 8), before=log_fr)

    # ---- step buttons -----------------------------------------------------
    btns_fr = tk.Frame(root, bg=C_BG)
    btns_fr.pack(fill="x", padx=22, pady=(2, 6))
    step_buttons = {}

    def make_step_button(parent, key, primary=True):
        s = STEPS[key]
        fg = "#06161b" if primary else C_TEXT
        bg = C_ACCENT if primary else C_PANEL2
        hv = C_ACCENT2 if primary else "#27505b"
        b = clickable(parent, s["label"], fg, bg, hv,
                      lambda k=key: run_step(k), anchor="w", padx=16, pady=9)
        b.pack(fill="x", pady=3)
        step_buttons[key] = b
        return b

    for k in ("auto_connect", "status", "ramtest", "install"):
        make_step_button(btns_fr, k, primary=True)
    sec = tk.Frame(btns_fr, bg=C_BG)
    sec.pack(fill="x", pady=(2, 0))
    for k in ("reinstall", "uninstall"):
        make_step_button(sec, k, primary=False)

    tk.Label(btns_fr, text="  Video  (goggles ↔ PC)", font=f_chip,
             fg=C_ACCENT, bg=C_BG, anchor="w").pack(fill="x", pady=(12, 2))
    vid = tk.Frame(btns_fr, bg=C_BG)
    vid.pack(fill="x")
    for k in ("video_live", "video_pull", "video_screen"):
        make_step_button(vid, k, primary=False)

    # ---- log --------------------------------------------------------------
    log_fr = tk.Frame(root, bg=C_BG)
    log_fr.pack(fill="both", expand=True, padx=22, pady=(6, 16))
    loghdr = tk.Frame(log_fr, bg=C_BG)
    loghdr.pack(fill="x", pady=(0, 2))
    tk.Label(loghdr, text="Log", font=f_chip, fg=C_ACCENT,
             bg=C_BG, anchor="w").pack(side="left")
    def copy_log():
        try:
            root.clipboard_clear()
            root.clipboard_append(log_txt.get("1.0", "end-1c"))
            copy_btn.config(text="Copied ✓")
            root.after(1200, lambda: copy_btn.config(text="Copy log"))
        except Exception:
            pass
    copy_btn = tk.Label(loghdr, text="Copy log", font=f_chip,
                        fg="#06161b", bg=C_ACCENT, padx=12, pady=2,
                        cursor="hand2")
    copy_btn.bind("<Button-1>", lambda e: copy_log())
    copy_btn.bind("<Enter>", lambda e: copy_btn.config(bg=C_ACCENT2))
    copy_btn.bind("<Leave>", lambda e: copy_btn.config(bg=C_ACCENT))
    copy_btn.pack(side="right")
    log_txt = tk.Text(log_fr, bg="#0e2027", fg=C_TEXT, font=f_mono,
                      relief="flat", wrap="word", height=11,
                      insertbackground=C_TEXT, padx=12, pady=10,
                      spacing1=1, spacing3=1)
    log_txt.pack(fill="both", expand=True, side="left")
    sb = tk.Scrollbar(log_fr, command=log_txt.yview)
    sb.pack(side="right", fill="y")
    log_txt.config(yscrollcommand=sb.set, state="disabled")
    log_txt.tag_config("ok", foreground=C_OK)
    log_txt.tag_config("warn", foreground=C_WARN)
    log_txt.tag_config("err", foreground=C_ERR)
    log_txt.tag_config("info", foreground=C_MUTED)

    def log(line, tag=None):
        log_txt.config(state="normal")
        log_txt.insert("end", line + "\n", tag or ())
        log_txt.see("end")
        log_txt.config(state="disabled")

    def log_scan_tag(line):
        low = line.lower()
        if any(w in low for w in ("[ok]", "complete", "ready", "online")):
            return "ok"
        if any(w in low for w in ("error", "fail", "did not take", "offline")):
            return "err"
        if any(w in low for w in ("[!]", "warn", "usberror")):
            return "warn"
        if line.startswith("[") or line.startswith("==="):
            return "info"
        return None

    # ---- chip updates from status output ----------------------------------
    def update_chips_from(output):
        low = output.lower()
        if "no devices" in low or "device not found" in low:
            set_chip("adb", "ADB: disconnected", C_ERR)
        elif "duml" in low or "2ca3" in low:
            set_chip("adb", "ADB: enabling", C_WARN)
        elif "online" in low or "root" in low or "status" in low:
            set_chip("adb", "ADB: connected", C_OK)
        if "permissive" in low:
            set_chip("selinux", "SELinux: Permissive", C_OK)
        elif "enforcing" in low:
            set_chip("selinux", "SELinux: Enforcing", C_WARN)
        if "install: stock" in low or ("stock" in low and "installed" not in low):
            set_chip("install", "Install: Stock", C_MUTED)
        elif "installed" in low or "installation complete" in low:
            set_chip("install", "Install: djAI", C_OK)

    # ---- worker -----------------------------------------------------------
    # toolya path (SELinux permissive) is machine-specific and never hard-coded
    # in the repo: $ODJI_TOOLYA, else installer/local.conf (TOOLYA=...), else PATH.
    def resolve_toolya():
        p = os.environ.get("ODJI_TOOLYA")
        if p and os.path.exists(p):
            return p
        lc = HERE / "local.conf"
        if lc.exists():
            try:
                for line in lc.read_text().splitlines():
                    if line.strip().startswith("TOOLYA="):
                        v = line.split("=", 1)[1].strip().strip('"')
                        if v and os.path.exists(v):
                            return v
            except Exception:
                pass
        return shutil.which("toolya") or ""
    toolya_path = resolve_toolya()
    run_env = dict(os.environ)
    if toolya_path:
        run_env["ODJI_TOOLYA"] = toolya_path

    def _run_one(spec, is_shell, buf):
        """Run one command (list or shell string), stream it, return rc.
        Starts a new session so a long step (screen cast) can be stopped by
        killing the whole process group."""
        proc = subprocess.Popen(
            spec, shell=is_shell, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, bufsize=1, cwd=str(REPO),
            env=run_env, start_new_session=True)
        running["proc"] = proc
        try:
            for ln in proc.stdout:
                ln = ln.rstrip("\n")
                buf.append(ln); q.put(("line", ln))
            proc.wait()
            return proc.returncode
        finally:
            running["proc"] = None

    def _subst(s):
        import tempfile
        pick = running.get("pick") or ""
        tmp = os.path.join(tempfile.gettempdir(), "djai_import.avi")
        return (s.replace("{PICK}", pick).replace("{TMP}", tmp)
                 .replace("{TOOLYA}", toolya_path).replace("{PY}", PY)
                 .replace("{FMT}", running.get("fmt") or "avi"))

    def worker(step_key):
        buf = []
        step = STEPS[step_key]
        try:
            if DEMO:
                for ln in demo_output(step_key):
                    buf.append(ln); q.put(("line", ln))
                q.put(("done", 0))
                return
            # Optional pre-step (e.g. append live-start). If it fails, stop here
            # so its error (e.g. "no devices") drives the recovery card.
            if step.get("pre_shell"):
                rc = _run_one(_subst(step["pre_shell"]), True, buf)
                if rc != 0:
                    q.put(("done", rc)); return
            # Main step: a multi-command sequence, a shell pipe, or a cmd list.
            if step.get("seq"):
                rc = 0
                for cmdstr in step["seq"]:
                    rc = _run_one(_subst(cmdstr), True, buf)
                    if rc != 0:
                        break
            elif step.get("shell"):
                rc = _run_one(_subst(step["shell"]), True, buf)
            else:
                rc = _run_one(step["cmd"], False, buf)
            # Optional cleanup (e.g. append live-stop) — always runs.
            if step.get("post_shell"):
                _run_one(_subst(step["post_shell"]), True, buf)
            q.put(("done", rc))
        except FileNotFoundError as e:
            q.put(("line", f"[!] Couldn't start command: {e}"))
            q.put(("done", 127))
        except Exception as e:  # noqa
            q.put(("line", f"[!] Error: {e}"))
            q.put(("done", 1))
        finally:
            running["buf"] = buf

    def set_buttons_enabled(enabled):
        for b in step_buttons.values():
            if enabled:
                b.config(fg=b._base_fg, cursor="hand2")
            else:
                b.config(fg="#5f8089", cursor="watch")

    def ask_download_format():
        """Small modal: MP4 (re-encoded) or AVI (original).
        Returns 'mp4', 'avi', or None if the user cancelled."""
        dlg = tk.Toplevel(root)
        dlg.title("Download format")
        dlg.configure(bg=C_PANEL)
        dlg.transient(root)
        dlg.resizable(False, False)
        choice = {"v": None}
        tk.Label(dlg, text="Download clips as", font=f_cardt, fg=C_ACCENT,
                 bg=C_PANEL).pack(padx=26, pady=(20, 4))
        tk.Label(dlg, text="MP4 — re-encoded (H.264) for easy playback everywhere.\n"
                           "AVI — the original MJPEG recording, unchanged.",
                 font=f_card, fg=C_MUTED, bg=C_PANEL, justify="center").pack(
                     padx=26, pady=(0, 14))
        row = tk.Frame(dlg, bg=C_PANEL)
        row.pack(padx=22, pady=(0, 20))

        def choose(v):
            choice["v"] = v
            dlg.destroy()

        for lbl, v, primary in (("MP4", "mp4", True),
                                ("AVI (original)", "avi", False)):
            fg = "#06161b" if primary else C_TEXT
            bg = C_ACCENT if primary else C_PANEL2
            hv = C_ACCENT2 if primary else "#27505b"
            b = clickable(row, lbl, fg, bg, hv, lambda vv=v: choose(vv),
                          anchor="center", padx=24, pady=8)
            b.pack(side="left", padx=6)
        dlg.protocol("WM_DELETE_WINDOW", dlg.destroy)
        dlg.update_idletasks()
        x = root.winfo_rootx() + (root.winfo_width() - dlg.winfo_width()) // 2
        y = root.winfo_rooty() + 130
        dlg.geometry(f"+{max(x, 0)}+{max(y, 0)}")
        dlg.grab_set()
        root.wait_window(dlg)
        return choice["v"]

    def run_step(step_key):
        if running["flag"]:
            return
        step = STEPS[step_key]
        if not DEMO:
            uses_installer = "cmd" in step and str(INSTALLER_PY) in step["cmd"]
            if uses_installer and not INSTALLER_PY.exists():
                show_card(card("installer.py missing",
                               [f"Expected: {INSTALLER_PY}",
                                "Launch this app from inside the djAI repo."],
                               color=C_ERR, buttons=(("OK", "dismiss"),)))
                return
            if step_key == "ramtest" and not RAM_SCRIPT.exists():
                show_card(card("RAM script missing",
                               [f"Expected: {RAM_SCRIPT}"],
                               color=C_ERR, buttons=(("OK", "dismiss"),)))
                return
            if step.get("needs_toolya") and not toolya_path:
                show_card(card(
                    "toolya not found",
                    ["SELinux permissive needs \"toolya\".",
                     "",
                     "Set ODJI_TOOLYA=/path/to/toolya, or add to",
                     "installer/local.conf:  TOOLYA=/path/to/toolya"],
                    color=C_WARN, buttons=(("OK", "dismiss"),)))
                return
            for binname in step.get("needs", []):
                if shutil.which(binname) is None:
                    show_card(card(
                        f"{binname} missing",
                        ["Live view / video import needs ffmpeg",
                         "(incl. ffplay).",
                         "",
                         "  macOS:   brew install ffmpeg",
                         "  Ubuntu:  sudo apt install ffmpeg",
                         "  Windows: ffmpeg.org/download  (ffmpeg.exe in PATH)"],
                        color=C_WARN, buttons=(("OK", "dismiss"),)))
                    return
        # File/folder picker, resolved on the UI thread before the worker runs.
        running["pick"] = ""
        if step.get("pick") and not DEMO:
            from tkinter import filedialog
            if step["pick"] == "dir":
                default = str(Path.home() / "Desktop" / "djAI-clips")
                p = filedialog.askdirectory(
                    title="Target folder for the recordings", initialdir=str(Path.home()))
                running["pick"] = p or default
                if not p:
                    os.makedirs(running["pick"], exist_ok=True)
            else:
                p = filedialog.askopenfilename(
                    title="Choose a video file",
                    filetypes=[("Video", "*.mp4 *.mov *.mkv *.avi *.m4v *.webp"),
                               ("All files", "*.*")])
                if not p:
                    return  # cancelled
                running["pick"] = p
        # Download format choice (MP4 re-encode vs original AVI).
        running["fmt"] = "avi"
        if step_key == "video_pull" and not DEMO:
            fmt = ask_download_format()
            if fmt is None:
                return  # cancelled
            running["fmt"] = fmt
            if fmt == "mp4" and shutil.which("ffmpeg") is None:
                show_card(card(
                    "ffmpeg missing",
                    ["MP4 download re-encodes with ffmpeg (H.264), which isn't",
                     "installed. Pick AVI instead, or install ffmpeg:",
                     "",
                     "  macOS:   brew install ffmpeg",
                     "  Ubuntu:  sudo apt install ffmpeg",
                     "  Windows: ffmpeg.org/download  (ffmpeg.exe in PATH)"],
                    color=C_WARN, buttons=(("OK", "dismiss"),)))
                return
        hide_card()
        running["flag"] = True
        running["step"] = step_key
        running["buf"] = []
        running["stopped"] = False
        running["timed_out"] = False
        set_buttons_enabled(False)
        log("", None)
        log(f"▶ {STEPS[step_key]['label'].strip()}", "info")
        threading.Thread(target=worker, args=(step_key,), daemon=True).start()
        if STEPS[step_key].get("stoppable"):
            show_card(card(
                "Screen cast running",
                ["Your computer screen is now live in the goggles.",
                 "",
                 "Stop it here, press BACK on the goggles, or just unplug",
                 "USB — any of these restores the normal goggles view."],
                color=C_ACTION,
                buttons=(("Stop screen cast", "stop_cast"),)))
        else:
            # If a step is still running after a moment (typically "waiting for
            # the goggles"), offer a Cancel so the search can never trap the user.
            def _offer_cancel(k=step_key):
                if running["flag"] and running["step"] == k and not running["stopped"]:
                    show_card(card(
                        "Still working… (waiting for the goggles)",
                        ["If this seems stuck — goggles asleep, or the USB needs a",
                         "replug — cancel and try again.",
                         "",
                         "Tip: wake the goggles (display ON), replug the USB-C cable,",
                         "then start again."],
                        color=C_ACTION, buttons=(("Cancel", "stop_cast"),)))
            root.after(2500, _offer_cancel)

        # Watchdog: whatever happens (goggles asleep / powered off / USB pulled /
        # no response), auto-stop the step after its deadline so the app can never
        # hang -- it always returns to the neutral, ready state with a clear card.
        to = _step_timeout(step_key)
        if to and not DEMO:
            def _watchdog(k=step_key):
                if running["flag"] and running["step"] == k and not running["stopped"]:
                    running["timed_out"] = True
                    log("… no response in time — stopping so nothing stays stuck",
                        "warn")
                    _stop_running()
            root.after(int(to * 1000), _watchdog)

    def pump():
        try:
            while True:
                kind, payload = q.get_nowait()
                if kind == "line":
                    log(payload, log_scan_tag(payload))
                    if REASSURE[0] in payload.lower():
                        log("    ℹ " + REASSURE[1], "warn")
                elif kind == "done":
                    finish(payload)
        except queue.Empty:
            pass
        root.after(120, pump)

    def finish(returncode):
        running["flag"] = False
        set_buttons_enabled(True)
        output = "\n".join(running["buf"])
        step_key = running["step"]
        update_chips_from(output)
        ok, c = classify(step_key, output, returncode)
        step = STEPS.get(step_key, {})
        if running.get("stopped") and not step.get("end_is_success"):
            # Stopped (watchdog timeout or user Cancel) -> back to neutral/ready,
            # never a hang. Buttons were already re-enabled above.
            if running.get("timed_out"):
                log("• timed out — back to ready", "warn")
                show_card(card(
                    "No response from the goggles",
                    ["The goggles didn't answer in time, so the step was stopped —",
                     "nothing is left hanging; the app is ready again.",
                     "",
                     "Make sure the goggles are ON (display awake), replug the",
                     "USB-C cable (avoid hubs/adapters if you can), then try again."],
                    color=C_WARN, buttons=(("Try again", "retry"),
                                           ("OK", "dismiss"))))
            else:
                log("• canceled — back to ready", "warn")
                show_card(card(
                    "Canceled",
                    ["Canceled; the app is ready again. Wake the goggles (display",
                     "ON), replug the USB-C cable, then try again."],
                    color=C_WARN, buttons=(("Try again", "retry"),
                                           ("OK", "dismiss"))))
            return
        if not ok and c is GENERIC_FAIL and (running.get("stopped")
                                             or step.get("end_is_success")):
            # Intentional Stop of a stream step, or a stream whose only real
            # failures are the start-time checks (already surfaced by classify):
            # a non-zero exit just means the stream ended -> success.
            ok, c = True, step.get("on_success")
        if ok:
            log("✓ done", "ok")
        else:
            log("✗ this step needs an action from you (see above)", "warn")
        show_card(c)

    def _stop_running():
        """Stop a running stoppable step (the screen cast): kill the whole
        process group. Killing the shell triggers its cleanup, and the goggles
        restore themselves on-device once the bridge exits."""
        import signal
        running["stopped"] = True
        proc = running.get("proc")
        if not proc:
            return
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
        except Exception:
            try:
                proc.terminate()
            except Exception:
                pass

        def _hard():
            p = running.get("proc")
            if p and p.poll() is None:
                try:
                    os.killpg(os.getpgid(p.pid), signal.SIGKILL)
                except Exception:
                    try:
                        p.kill()
                    except Exception:
                        pass
        root.after(2500, _hard)

    # ---- card button actions ---------------------------------------------
    def card_action(actkey):
        if actkey == "dismiss":
            hide_card()
        elif actkey == "stop_cast":
            log("… stopping the screen cast", "warn")
            _stop_running()
        elif actkey == "retry":
            k = running["step"] or "status"
            hide_card()
            run_step(k)
        elif actkey in STEPS:
            hide_card()
            run_step(actkey)
        else:
            hide_card()

    # intro
    log("Welcome to the djAI installer.", "ok")
    log("Connect the goggles over USB-C and click \"1  Connect & status\".",
        "info")
    if DEMO:
        log("DEMO mode: nothing is actually run; the steps show simulated "
            "output so you can see every help card.", "warn")
    if not DEMO and shutil.which("adb") is None:
        log("[!] 'adb' not found in PATH. installer.py also looks for adb in "
            "standard paths; if a step fails, install adb "
            "(Android platform-tools).", "warn")

    root.after(120, pump)
    return root


def main():
    try:
        import tkinter  # noqa
    except Exception:
        sys.stderr.write(
            "\nTkinter is not available.\n"
            "  macOS (Homebrew Python):  brew install python-tk\n"
            "  Debian/Ubuntu:            sudo apt install python3-tk\n"
            "  Fedora:                   sudo dnf install python3-tkinter\n"
            "Or use the classic installer: "
            "python3 installer/installer.py --menu\n\n")
        return 2
    build_gui().mainloop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
