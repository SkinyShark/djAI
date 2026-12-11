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
def card(title, body, color=C_ACTION, buttons=(("Nochmal versuchen", "retry"),)):
    return {"title": title, "body": body, "color": color, "buttons": list(buttons)}

# Patterns matched (case-insensitive substring) against a finished step's
# combined stdout+stderr, in order. First hit wins. These encode every failure
# mode we actually hit bringing the goggles up.
ERROR_PATTERNS = [
    # --- USB / ADB link dropped -------------------------------------------
    ("no devices", card(
        "USB-Verbindung weg",
        ["Die Brille meldet sich nicht über ADB.",
         "",
         "1. Brille EINSCHALTEN (Display muss an sein — kein Standby).",
         "2. USB-C-DATENkabel einmal NEU EINSTECKEN (ein echtes Datenkabel,",
         "   nicht nur ein Ladekabel).",
         "3. Dann unten auf »Kabel neu gesteckt → nochmal« klicken."],
        buttons=(("Kabel neu gesteckt → nochmal", "retry"),))),
    ("device not found", card(
        "USB-Verbindung weg",
        ["Kein Gerät gefunden.",
         "",
         "USB-C-Datenkabel neu einstecken, Brille muss an sein, dann nochmal."],
        buttons=(("Kabel neu gesteckt → nochmal", "retry"),))),
    ("offline", card(
        "Brille »offline«",
        ["ADB sieht die Brille, kann aber nicht reden (Standby/USB verklemmt).",
         "",
         "USB-C-Kabel einmal neu einstecken, dann nochmal."],
        buttons=(("Kabel neu gesteckt → nochmal", "retry"),))),
    ("waiting for dji", card(
        "Brille nicht im Datenmodus",
        ["Die Brille kommt über USB nicht durch (DUML/ADB).",
         "",
         "Typisch nach einem Permissive-Poke: der USB »verklebt«.",
         "→ USB-Kabel der Brille 1× ab- und wieder anstecken, dann nochmal."],
        color=C_WARN, buttons=(("Kabel neu gesteckt → nochmal", "retry"),))),

    # --- DUML / first-time ADB enable -------------------------------------
    ("winusb", card(
        "Windows-Treiber fehlt",
        ["Für den allerersten ADB-Start über DUML braucht Windows den",
         "WinUSB-Treiber für das Gerät 2ca3:0020.",
         "",
         "Mit »Zadig« den WinUSB-Treiber auf 2ca3:0020 setzen, dann nochmal."],
        color=C_WARN)),
    ("no backend", card(
        "libusb/pyusb fehlt",
        ["Der erste ADB-Start über DUML braucht pyusb + libusb.",
         "",
         "Fix:  pip3 install pyusb      (macOS zusätzlich: brew install libusb)",
         "Danach nochmal. (Ist ADB schon aktiv, kannst du DUML überspringen.)"],
        color=C_WARN)),
    ("pyusb", card(
        "pyusb fehlt",
        ["Fix:  pip3 install pyusb   (macOS: zusätzlich brew install libusb)",
         "Danach nochmal versuchen."],
        color=C_WARN)),

    # --- SELinux / toolya --------------------------------------------------
    ("did not take", card(
        "SELinux-Poke hat nicht gegriffen",
        ["Das passiert manchmal beim 1. Versuch (KASLR).",
         "",
         "Einfach nochmal — der 2. Versuch klappt fast immer."],
        color=C_WARN)),
    ("toolya not found", card(
        "toolya nicht gefunden",
        ["Zum automatischen SELinux-Permissive wird »toolya« gebraucht.",
         "",
         "Setze die Umgebungsvariable ODJI_TOOLYA auf den Pfad zu toolya,",
         "oder boote die Brille bereits im Permissive-Modus. Dann nochmal."],
        color=C_WARN)),
    ("enforcing", card(
        "SELinux noch »Enforcing«",
        ["Permissive wurde noch nicht gesetzt.",
         "",
         "Nochmal versuchen (2. toolya-Versuch greift meist)."],
        color=C_WARN)),

    # --- video tools (ffmpeg / live stream) --------------------------------
    ("command not found", card(
        "ffmpeg/ffplay fehlt",
        ["Für das Live-Bild und den Video-Import wird ffmpeg (mit ffplay)",
         "gebraucht.",
         "",
         "  macOS:          brew install ffmpeg",
         "  Windows:        https://ffmpeg.org/download.html  (ffmpeg.exe in PATH)",
         "  Debian/Ubuntu:  sudo apt install ffmpeg",
         "Danach nochmal."],
        color=C_WARN)),
    ("no such file or directory", card(
        "Kein Live-Bild / keine Aufnahmen",
        ["Auf der Brille läuft gerade kein Analog-Bild (oder es gibt noch keine",
         "Aufnahmen).",
         "",
         "Erst »2  Analog testen« starten (oder die Brille in den Analog-Modus",
         "bringen), dann nochmal."],
        color=C_WARN)),
]

# USBError at the 0x65 enable step is NOT a failure — it's the success signal
# (the device re-enumerates). We surface it as reassurance if it appears.
REASSURE = ("usberror", "Ein kurzer USB-Fehler/Neuverbindung hier ist NORMAL — "
                        "das ist das Erfolgssignal. Einen Moment warten.")

# ----------------------------------------------------------------------------
# Steps — the buttons the user actually clicks.
# cmd is a list; {PY}/{INST}/{RAM} are filled in. success_markers confirm a
# good run; on_success is the card shown afterwards (incl. physical steps).
# ----------------------------------------------------------------------------
PY = sys.executable or "python3"

STEPS = {
    "auto_connect": {
        "label": "▶  Analog starten (geführt)  —  djAI in die Brille",
        "needs_toolya": True,
        "seq": [
            "perl -e 'alarm 130; exec @ARGV' {PY} installer/installer.py --status --yes",
            'adb kill-server >/dev/null 2>&1; "{TOOLYA}" selinux permissive --yes; '
            'adb start-server >/dev/null 2>&1; sleep 2',
        ],
        "success": ["permissive"],
        "on_success": card(
            "ADB + Permissive gesetzt — jetzt USB 1× neu stecken",
            ["SELinux ist jetzt permissive. Auf dieser Brille »verklebt« der USB",
             "nach diesem Schritt einmal — das ist normal, kein Fehler.",
             "",
             "→ Zieh das USB-Kabel der Brille kurz ab und steck es wieder an,",
             "   dann unten auf »Weiter: djAI starten«."],
            color=C_ACTION, buttons=(("Weiter: djAI starten", "auto_deploy"),
                                     ("Abbrechen", "dismiss"))),
    },
    "auto_deploy": {
        "label": "(intern) djAI in RAM nach Replug",
        "seq": [
            "perl -e 'alarm 130; exec @ARGV' {PY} installer/installer.py --status --yes",
            "/bin/sh sdr/odji_analog_start.sh",
        ],
        "success": ["session ready", "ready"],
        "on_success": card(
            "djAI läuft (RAM)",
            ["Rename, Player + Galerie sind jetzt auf der Brille — RAM-only,",
             "kein Reboot. Setz im djAI-Menü die Analog-Quelle.",
             "",
             "Beim Neustart der Brille ist wieder alles Stock."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "status": {
        "label": "1  Verbinden & Status",
        "desc":  "Brille per USB-C verbinden, ADB einschalten, Zustand zeigen.",
        "cmd":   [PY, str(INSTALLER_PY), "--status", "--yes"],
        "success": ["status", "firmware", "rf-state", "stock", "installed"],
        "on_success": card(
            "Verbunden",
            ["Status oben aktualisiert. Weiter mit »Analog testen« (ohne Risiko)",
             "oder »djAI installieren« (dauerhaft)."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "ramtest": {
        "label": "2  Analog testen  (RAM, kein Reboot)",
        "desc":  "djAI nur in den Arbeitsspeicher laden. Nichts wird fest geschrieben.",
        "cmd":   ["/bin/sh", str(RAM_SCRIPT)],
        "success": ["session ready", "ready"],
        "on_success": card(
            "djAI läuft (RAM)",
            ["Setz im djAI-Menü die Analog-Quelle und teste alles.",
             "",
             "Hinweis: Das überlebt KEINEN Neustart. Für dauerhaft danach",
             "»djAI installieren« klicken."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "install": {
        "label": "3  djAI installieren  (dauerhaft)",
        "desc":  "Fest nach /vendor schreiben. Überlebt den Neustart.",
        "cmd":   [PY, str(INSTALLER_PY), "--yes"],
        "success": ["installation complete", "installed", "success"],
        "on_success": card(
            "Installiert — jetzt neu starten",
            ["djAI ist dauerhaft installiert.",
             "",
             "JETZT DIE BRILLE NEU STARTEN:",
             "  • im Brillen-Menü »Neustart«, ODER",
             "  • Power-Taste lang halten bis ganz aus, dann wieder an.",
             "",
             "Nach dem Neustart startet djAI von selbst."],
            color=C_ACTION, buttons=(("Brille neu gestartet", "status"),
                                     ("Später", "dismiss"))),
    },
    "reinstall": {
        "label": "Reparieren / neu aufspielen",
        "desc":  "Dateien, SELinux und Crash-Schutz sauber neu setzen.",
        "cmd":   [PY, str(INSTALLER_PY), "--reinstall", "--yes"],
        "success": ["complete", "installed", "success", "repair"],
        "on_success": card(
            "Repariert — neu starten",
            ["Fertig. Brille einmal neu starten (Menü oder Power lang halten)."],
            color=C_ACTION, buttons=(("Brille neu gestartet", "status"),
                                     ("Später", "dismiss"))),
    },
    "uninstall": {
        "label": "Deinstallieren  (100% Stock)",
        "desc":  "djAI entfernen, Original-/vendor wiederherstellen.",
        "cmd":   [PY, str(INSTALLER_PY), "--uninstall", "--yes"],
        "success": ["stock", "restored", "uninstall", "complete"],
        "on_success": card(
            "Deinstalliert — neu starten",
            ["Original wiederhergestellt. Brille einmal neu starten,",
             "dann ist sie wieder 100% Stock."],
            color=C_ACTION, buttons=(("Brille neu gestartet", "status"),
                                     ("Später", "dismiss"))),
    },

    # ---- Video out / in (next to the install buttons) ---------------------
    "video_live": {
        "label": "Video live ansehen   (Brille → PC)",
        "desc":  "Spiegelt den echten Brillen-Display auf den Computer — DJI O4 "
                 "(digital) genauso wie Analog, inkl. Menüs.",
        "needs": ["ffplay"],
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
        "success": [],
        "on_success": card(
            "Live-Ansicht beendet",
            ["Das Spiegel-Fenster wurde geschlossen; die Brille läuft normal weiter.",
             "Es zeigt den echten Brillen-Screen — O4 digital genauso wie Analog."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "video_pull": {
        "label": "Aufnahmen holen   (Brille → PC)",
        "desc":  "DVR-Clips holen — legt automatisch »djAI/<Datum>« im gewählten Ordner an.",
        "pick": "dir",
        # Auto-create a dated djAI folder: <gewählter Ordner>/djAI_JJJJ-MM-TT/ , with
        # the clips flat inside (no nested AnalG3N/djAI subfolder) and EVERY clip
        # renamed to djAI_NNNN.avi -- so even legacy clips still named AnalG3N_ on
        # the card arrive on the PC as djAI. Pulls both the current djAI DVR dir
        # and any old AnalG3N dir.
        "shell": 'DST="{PICK}/djAI_$(date +%Y-%m-%d)"; mkdir -p "$DST" && '
                 'echo "[i] Ziel-Ordner: $DST" && GOT=0; '
                 'for SRC in /mnt/media_rw/sdcard0/DCIM/djAI /sdcard/DCIM/djAI '
                 '/mnt/media_rw/sdcard0/DCIM/AnalG3N /sdcard/DCIM/AnalG3N; do '
                 'adb pull "$SRC" "$DST" 2>/dev/null && GOT=1; done; '
                 # Flatten every .avi (from any pulled subdir) into $DST and rename
                 # AnalG3N_* -> djAI_*, then hard-remove the leftover subfolders so
                 # no AnalG3N (or djAI) subdir and no thumbnail/playlist junk remain.
                 'find "$DST" -type f -name "*.avi" | while IFS= read -r f; do '
                 'nn=$(basename "$f" | sed "s/^AnalG3N_/djAI_/"); '
                 '[ "$f" = "$DST/$nn" ] || mv -f "$f" "$DST/$nn" 2>/dev/null; done; '
                 'rm -rf "$DST/djAI" "$DST/AnalG3N" 2>/dev/null; '
                 'n=$(ls "$DST"/*.avi 2>/dev/null | wc -l | tr -d " "); '
                 '[ "$GOT" = 1 ] && echo "[ok] $n Clips in $DST (als djAI_*.avi)" '
                 '|| echo "[i] keine Aufnahmen auf der Brille gefunden"',
        "success": ["[ok] Aufnahmen", "keine Aufnahmen", "pulled"],
        "on_success": card(
            "Aufnahmen geholt",
            ["Die Clips liegen flach im Ordner »djAI_<Datum>« im gewählten Ordner."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "video_screen": {
        "label": "Rechner-Screen in die Brille  (PC → Brille, live)",
        "desc":  "Mac-Bildschirm live in die Goggles (eyepiece, bis 100 fps).",
        "needs": ["ffmpeg"],
        "shell": "/bin/bash tools/eyepiece/eyepiece_start.sh",
        "trust_rc": True,
        "success": [],
        "on_success": card(
            "Screen-Cast beendet",
            ["Stream gestoppt, normale Brillen-Oberfläche wiederhergestellt.",
             "",
             "(Beenden war per BACK an der Brille oder Fenster schließen.)",
             "Voraussetzung: Analog/Permissive läuft — sonst erst",
             "»Analog starten (geführt)«."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
}

GENERIC_FAIL = card(
    "Das hat nicht geklappt",
    ["Der Schritt ist mit einem Fehler beendet worden (siehe Log unten).",
     "",
     "Häufigste Ursachen & Lösung:",
     "  • USB-C-Kabel einmal neu einstecken, Brille muss an sein.",
     "  • Falls gerade installiert/neu gestartet: 10 s warten, dann nochmal.",
     "  • Immer noch? Nochmal versuchen — viele Schritte greifen beim 2. Mal."],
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
        "[i] g3_mirror: ADB-Forward 127.0.0.1:5900 -> AG3N-Display-Stream.",
        "[i] ffplay-Fenster geöffnet — Brillen-Display (O4/Analog) läuft...",
        "[i] Fenster geschlossen, Proximity-Auto-Sleep wiederhergestellt.",
    ],
    "video_pull": [
        "[i] Ziel-Ordner: ~/Desktop/djAI_2026-12-11",
        "/djAI/: 12 files pulled, 0 skipped. 41.2 MB/s (19360042 bytes in 0.4s)",
        "[ok] Aufnahmen in ~/Desktop/djAI_2026-12-11",
    ],
    "video_screen": [
        "== eyepiece_bridge deployen & starten ==",
        "[ep] STREAM gesendet  1920 1080 100",
        "== Stream läuft. RAUS: BACK an der Brille, oder Fenster schließen. ==",
        "== Normale Brillen-Oberfläche wiederhergestellt. ==",
    ],
    "auto_connect": [
        "[i] DJI Goggles detected in DUML mode (2ca3:0020)!",
        "[ok] ADB root shell active!",
        "[i] SELinux permissive via toolya ...",
        "SELinux: Permissive",
    ],
    "auto_deploy": [
        "[i] ADB re-check nach Replug ...",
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
        seq = DEMO_SEQUENCES.get(step_key, ["[demo] (nichts zu tun)"])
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
    running = {"flag": False, "step": None, "buf": []}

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

    tk.Label(btns_fr, text="  Video  (Brille ↔ PC)", font=f_chip,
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
    tk.Label(loghdr, text="Protokoll", font=f_chip, fg=C_ACCENT,
             bg=C_BG, anchor="w").pack(side="left")
    def copy_log():
        try:
            root.clipboard_clear()
            root.clipboard_append(log_txt.get("1.0", "end-1c"))
            copy_btn.config(text="Kopiert ✓")
            root.after(1200, lambda: copy_btn.config(text="Protokoll kopieren"))
        except Exception:
            pass
    copy_btn = tk.Label(loghdr, text="Protokoll kopieren", font=f_chip,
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
            set_chip("adb", "ADB: getrennt", C_ERR)
        elif "duml" in low or "2ca3" in low:
            set_chip("adb", "ADB: wird aktiviert", C_WARN)
        elif "online" in low or "root" in low or "status" in low:
            set_chip("adb", "ADB: verbunden", C_OK)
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
        """Run one command (list or shell string), stream it, return rc."""
        proc = subprocess.Popen(
            spec, shell=is_shell, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, bufsize=1, cwd=str(REPO),
            env=run_env)
        for ln in proc.stdout:
            ln = ln.rstrip("\n")
            buf.append(ln); q.put(("line", ln))
        proc.wait()
        return proc.returncode

    def _subst(s):
        import tempfile
        pick = running.get("pick") or ""
        tmp = os.path.join(tempfile.gettempdir(), "djai_import.avi")
        return (s.replace("{PICK}", pick).replace("{TMP}", tmp)
                 .replace("{TOOLYA}", toolya_path).replace("{PY}", PY))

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
            q.put(("line", f"[!] Konnte Befehl nicht starten: {e}"))
            q.put(("done", 127))
        except Exception as e:  # noqa
            q.put(("line", f"[!] Fehler: {e}"))
            q.put(("done", 1))
        finally:
            running["buf"] = buf

    def set_buttons_enabled(enabled):
        for b in step_buttons.values():
            if enabled:
                b.config(fg=b._base_fg, cursor="hand2")
            else:
                b.config(fg="#5f8089", cursor="watch")

    def run_step(step_key):
        if running["flag"]:
            return
        step = STEPS[step_key]
        if not DEMO:
            uses_installer = "cmd" in step and str(INSTALLER_PY) in step["cmd"]
            if uses_installer and not INSTALLER_PY.exists():
                show_card(card("installer.py fehlt",
                               [f"Erwartet: {INSTALLER_PY}",
                                "Starte diese App aus dem djAI-Repo heraus."],
                               color=C_ERR, buttons=(("OK", "dismiss"),)))
                return
            if step_key == "ramtest" and not RAM_SCRIPT.exists():
                show_card(card("RAM-Script fehlt",
                               [f"Erwartet: {RAM_SCRIPT}"],
                               color=C_ERR, buttons=(("OK", "dismiss"),)))
                return
            if step.get("needs_toolya") and not toolya_path:
                show_card(card(
                    "toolya nicht gefunden",
                    ["Für SELinux permissive wird »toolya« gebraucht.",
                     "",
                     "Setze ODJI_TOOLYA=/pfad/zu/toolya, oder trag in",
                     "installer/local.conf  ein:  TOOLYA=/pfad/zu/toolya"],
                    color=C_WARN, buttons=(("OK", "dismiss"),)))
                return
            for binname in step.get("needs", []):
                if shutil.which(binname) is None:
                    show_card(card(
                        f"{binname} fehlt",
                        ["Für Live-Bild / Video-Import wird ffmpeg (inkl. ffplay)",
                         "gebraucht.",
                         "",
                         "  macOS:   brew install ffmpeg",
                         "  Ubuntu:  sudo apt install ffmpeg",
                         "  Windows: ffmpeg.org/download  (ffmpeg.exe in den PATH)"],
                        color=C_WARN, buttons=(("OK", "dismiss"),)))
                    return
        # File/folder picker, resolved on the UI thread before the worker runs.
        running["pick"] = ""
        if step.get("pick") and not DEMO:
            from tkinter import filedialog
            if step["pick"] == "dir":
                default = str(Path.home() / "Desktop" / "djAI-clips")
                p = filedialog.askdirectory(
                    title="Zielordner für die Aufnahmen", initialdir=str(Path.home()))
                running["pick"] = p or default
                if not p:
                    os.makedirs(running["pick"], exist_ok=True)
            else:
                p = filedialog.askopenfilename(
                    title="Videodatei wählen",
                    filetypes=[("Video", "*.mp4 *.mov *.mkv *.avi *.m4v *.webp"),
                               ("Alle Dateien", "*.*")])
                if not p:
                    return  # cancelled
                running["pick"] = p
        hide_card()
        running["flag"] = True
        running["step"] = step_key
        running["buf"] = []
        set_buttons_enabled(False)
        log("", None)
        log(f"▶ {STEPS[step_key]['label'].strip()}", "info")
        threading.Thread(target=worker, args=(step_key,), daemon=True).start()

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
        if ok:
            log("✓ fertig", "ok")
        else:
            log("✗ Schritt braucht einen Schritt von dir (siehe oben)", "warn")
        show_card(c)

    # ---- card button actions ---------------------------------------------
    def card_action(actkey):
        if actkey == "dismiss":
            hide_card()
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
    log("Willkommen beim djAI-Installer.", "ok")
    log("Schließe die Brille per USB-C an und klicke »1  Verbinden & Status«.",
        "info")
    if DEMO:
        log("DEMO-Modus: nichts wird wirklich ausgeführt; die Schritte zeigen "
            "simulierte Ausgaben, damit du jede Hilfe-Karte siehst.", "warn")
    if not DEMO and shutil.which("adb") is None:
        log("[!] 'adb' nicht im PATH gefunden. installer.py sucht adb auch in "
            "Standardpfaden; falls ein Schritt scheitert, adb installieren "
            "(Android platform-tools).", "warn")

    root.after(120, pump)
    return root


def main():
    try:
        import tkinter  # noqa
    except Exception:
        sys.stderr.write(
            "\nTkinter ist nicht verfügbar.\n"
            "  macOS (Homebrew-Python):  brew install python-tk\n"
            "  Debian/Ubuntu:            sudo apt install python3-tk\n"
            "  Fedora:                   sudo dnf install python3-tkinter\n"
            "Alternativ den klassischen Installer nutzen: "
            "python3 installer/installer.py --menu\n\n")
        return 2
    build_gui().mainloop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
