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

DEMO = "--demo" in sys.argv[1:]

# ----------------------------------------------------------------------------
# djAI palette (same teal family as the home wallpaper / theme).
# ----------------------------------------------------------------------------
C_BG      = "#0b171b"   # window background (deep teal-black)
C_PANEL   = "#12272d"   # cards / log background
C_PANEL2  = "#19343c"   # raised panel
C_ACCENT  = "#53b9cf"   # djAI cyan
C_ACCENT2 = "#2f8aa0"   # darker cyan (hover/pressed)
C_TEXT    = "#d7ecf0"   # primary text
C_MUTED   = "#7fa6ad"   # secondary text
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
def classify(step_key, output):
    """Return (ok, card) for a finished step based on its output."""
    low = output.lower()
    for pat, c in ERROR_PATTERNS:
        if pat in low:
            return (False, c)
    markers = STEPS.get(step_key, {}).get("success", [])
    if any(m in low for m in markers):
        return (True, STEPS[step_key].get("on_success"))
    # No known error, no clear success marker -> treat as failure to be safe.
    return (False, GENERIC_FAIL)


def build_gui():
    import tkinter as tk
    from tkinter import font as tkfont

    root = tk.Tk()
    root.title("djAI Installer")
    root.configure(bg=C_BG)
    root.geometry("860x660")
    root.minsize(760, 560)

    f_h1   = tkfont.Font(family="Helvetica", size=26, weight="bold")
    f_sub  = tkfont.Font(family="Helvetica", size=12)
    f_btn  = tkfont.Font(family="Helvetica", size=14, weight="bold")
    f_desc = tkfont.Font(family="Helvetica", size=10)
    f_mono = tkfont.Font(family="Menlo", size=11)
    f_card = tkfont.Font(family="Helvetica", size=12)
    f_cardt= tkfont.Font(family="Helvetica", size=15, weight="bold")
    f_chip = tkfont.Font(family="Helvetica", size=11, weight="bold")

    # shared run state
    q = queue.Queue()
    running = {"flag": False, "step": None, "buf": []}

    # ---- header -----------------------------------------------------------
    head = tk.Frame(root, bg=C_BG)
    head.pack(fill="x", padx=22, pady=(18, 6))
    tk.Label(head, text="djAI", font=f_h1, fg=C_ACCENT, bg=C_BG).pack(side="left")
    tk.Label(head, text="  Installer" + ("   — DEMO" if DEMO else ""),
             font=f_sub, fg=C_MUTED, bg=C_BG).pack(side="left", pady=(14, 0))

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
            b = tk.Button(card_btns, text=label, font=f_btn, fg="#07171b",
                          bg=c["color"], activebackground=C_ACCENT2,
                          relief="flat", padx=14, pady=6, cursor="hand2",
                          command=lambda a=actkey: card_action(a))
            b.pack(side="left", padx=(4, 6))
        card_fr.pack(fill="x", padx=22, pady=(4, 8), before=log_fr)

    # ---- step buttons -----------------------------------------------------
    btns_fr = tk.Frame(root, bg=C_BG)
    btns_fr.pack(fill="x", padx=22, pady=(2, 6))
    step_buttons = {}

    def make_step_button(parent, key, primary=True):
        s = STEPS[key]
        holder = tk.Frame(parent, bg=C_BG)
        b = tk.Button(holder, text=s["label"], font=f_btn,
                      fg="#07171b" if primary else C_TEXT,
                      bg=C_ACCENT if primary else C_PANEL2,
                      activebackground=C_ACCENT2, relief="flat",
                      anchor="w", padx=16, pady=10, cursor="hand2",
                      command=lambda k=key: run_step(k))
        b.pack(fill="x")
        tk.Label(holder, text="   " + s["desc"], font=f_desc, fg=C_MUTED,
                 bg=C_BG, anchor="w").pack(fill="x", pady=(1, 0))
        holder.pack(fill="x", pady=4)
        step_buttons[key] = b
        return holder

    for k in ("status", "ramtest", "install"):
        make_step_button(btns_fr, k, primary=True)
    sec = tk.Frame(btns_fr, bg=C_BG)
    sec.pack(fill="x", pady=(2, 0))
    for k in ("reinstall", "uninstall"):
        make_step_button(sec, k, primary=False)

    # ---- log --------------------------------------------------------------
    log_fr = tk.Frame(root, bg=C_BG)
    log_fr.pack(fill="both", expand=True, padx=22, pady=(6, 16))
    tk.Label(log_fr, text="Protokoll", font=f_desc, fg=C_MUTED,
             bg=C_BG, anchor="w").pack(fill="x")
    log_txt = tk.Text(log_fr, bg=C_PANEL, fg=C_TEXT, font=f_mono,
                      relief="flat", wrap="word", height=10,
                      insertbackground=C_TEXT, padx=10, pady=8)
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
    def worker(step_key):
        buf = []
        try:
            if DEMO:
                for ln in demo_output(step_key):
                    buf.append(ln); q.put(("line", ln))
                q.put(("done", 0))
            else:
                cmd = STEPS[step_key]["cmd"]
                proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True,
                                        bufsize=1, cwd=str(REPO))
                for ln in proc.stdout:
                    ln = ln.rstrip("\n")
                    buf.append(ln); q.put(("line", ln))
                proc.wait()
                q.put(("done", proc.returncode))
        except FileNotFoundError as e:
            q.put(("line", f"[!] Konnte Befehl nicht starten: {e}"))
            q.put(("done", 127))
        except Exception as e:  # noqa
            q.put(("line", f"[!] Fehler: {e}"))
            q.put(("done", 1))
        finally:
            running["buf"] = buf

    def set_buttons_enabled(enabled):
        st = "normal" if enabled else "disabled"
        for b in step_buttons.values():
            b.config(state=st)

    def run_step(step_key):
        if running["flag"]:
            return
        if not DEMO:
            if step_key != "ramtest" and not INSTALLER_PY.exists():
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
        ok, c = classify(step_key, output)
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
