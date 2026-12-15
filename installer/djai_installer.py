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

# Dependency provisioning (adb/ffmpeg/ffplay/libusb/toolya download). Optional:
# the app still runs for a user who already has everything on PATH.
try:
    import deps as _deps
except Exception:
    try:
        from installer import deps as _deps  # when imported as a package
    except Exception:
        _deps = None

# ----------------------------------------------------------------------------
# Paths — the GUI lives in <repo>/installer/, scripts are siblings / one up.
# ----------------------------------------------------------------------------
# In a PyInstaller bundle the scripts (installer/, tools/, sdr/) are unpacked
# under _MEIPASS; in dev they sit around this file. _run_one runs steps with
# cwd=REPO, so relative paths like "tools/g3_mirror.py" resolve either way.
if getattr(sys, "frozen", False):
    REPO = Path(getattr(sys, "_MEIPASS", Path(sys.executable).resolve().parent))
    HERE = REPO / "installer"
else:
    HERE = Path(__file__).resolve().parent
    REPO = HERE.parent
INSTALLER_PY = HERE / "installer.py"
ANALOG_DEPLOY = HERE / "analog_deploy.py"   # cross-platform RAM deploy (Py port)
EP_RUN = REPO / "tools" / "eyepiece" / "ep_run.py"  # screen->goggles cast (Py port)
HOST_STEPS = HERE / "host_steps.py"   # Windows: the /bin/sh steps below, in Python
RAM_SCRIPT = REPO / "sdr" / "odji_analog_start.sh"
ASSETS = HERE / "assets"

DEMO = "--demo" in sys.argv[1:]

# Local diagnostics log: everything the on-screen log shows is also appended here
# so a failed run can be inspected afterwards. Local only, never committed/pushed;
# the path is computed at runtime (no hard-coded personal paths).
LOG_PATH = Path.home() / "djAI_installer.log"
try:
    _LOGF = open(LOG_PATH, "w", buffering=1)
    _LOGF.write("# djAI installer log — %s\n"
                % time.strftime("%Y-%m-%d %H:%M:%S"))
except Exception:
    _LOGF = None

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

# The per-user bin dir where deps.py downloads adb/ffmpeg/toolya. Create it and
# put it on PATH NOW -- before the USB/ADB watch and any child process run -- so
# that a fresh-Mac download (adb has no Homebrew to fall back on) lands in a dir
# already on PATH, for the GUI's own `adb` calls AND installer.py's find_adb().
if _deps is not None:
    try:
        _bd = _deps.bin_dir()
        _bd.mkdir(parents=True, exist_ok=True)
        if str(_bd) not in os.environ.get("PATH", "").split(os.pathsep):
            os.environ["PATH"] = str(_bd) + os.pathsep + os.environ.get("PATH", "")
    except Exception:
        pass

# Turnkey binaries shipped inside the frozen app (adb.exe + its DLLs, toolya.exe,
# ...) live under tools/bin in _MEIPASS. Put that on PATH NOW so the GUI's own
# shutil.which("adb") and every child process find them with no runtime download
# -- on Windows there is no Homebrew fallback, so a bundled adb is what makes the
# app work out of the box.
if getattr(sys, "frozen", False):
    for _bbd in (REPO / "tools" / "bin", REPO / "bin"):
        try:
            if _bbd.is_dir() and str(_bbd) not in os.environ.get("PATH", "").split(os.pathsep):
                os.environ["PATH"] = str(_bbd) + os.pathsep + os.environ.get("PATH", "")
        except Exception:
            pass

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
C_INFO    = "#5aa6e8"   # neutral info blue

# ----------------------------------------------------------------------------
# Recovery cards — each known situation maps to ONE clear instruction.
# A card: title, body lines, highlight colour, and the buttons it offers.
# Buttons are (label, action-key); the GUI knows how to run each action-key.
# ----------------------------------------------------------------------------
def card(title, body, color=C_ACTION, buttons=(("Try again", "retry"),), icon=None):
    return {"title": title, "body": body, "color": color,
            "buttons": list(buttons), "icon": icon}

# Patterns matched (case-insensitive substring) against a finished step's
# combined stdout+stderr, in order. First hit wins. These encode every failure
# mode we actually hit bringing the goggles up.
ERROR_PATTERNS = [
    # --- macOS screen-recording permission missing (screen cast) ----------
    ("need-screen-permission", card(
        "Allow screen recording first",
        ["macOS needs permission to capture this computer's screen.",
         "",
         "Open  System Settings → Privacy & Security → Screen Recording,",
         "switch on the entry for this app (or Terminal/Python), then click",
         '"Screen to goggles" again.',
         "",
         "You only grant it once — after that it starts without asking."],
        color=C_WARN, buttons=(("OK", "dismiss"),), icon="🖥️")),
    # --- couldn't get the goggles code from main --------------------------
    ("djai-stage-failed", card(
        "Couldn't fetch the goggles code",
        ["The installer gets the goggles code from the repo's main branch",
         "(GitHub), but that didn't work.",
         "",
         "Check your internet connection and try again. If you're testing a",
         "branch, set DJAI_REF (e.g. DJAI_REF=HEAD) before launching the app."],
        color=C_WARN, buttons=(("OK", "dismiss"),), icon="🌐")),
    # --- DUML handshake tried hard and still didn't go through -------------
    ("djai-connect-failed", card(
        "Replug the USB-C cable",
        ["The goggles didn't come online quickly (flaky Mac+DJI handshake).",
         "",
         "→ Unplug the USB-C cable and plug it back in. The app notices and",
         "   connects by itself within a few seconds.",
         "",
         "Still nothing? Power-cycle the goggles (hold power ~5 s off, then on)",
         "or reseat the hub, then replug."],
        color=C_WARN, buttons=(("OK", "dismiss"),), icon="🔌")),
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
    # NOTE: no "waiting for dji" pattern here on purpose. That line
    # ("Waiting for DJI Goggles 3 over USB-C ...") is printed at the START of
    # every connect, including successful ones, so matching it flagged a good
    # connection as a failure. A genuine stuck wait is handled by the watchdog
    # timeout / Cancel instead, which never reaches classify().

    # --- DUML / first-time ADB enable -------------------------------------
    ("winusb", card(
        "One-time USB setup",
        ["To reach the goggles the first time, Windows needs the WinUSB",
         "driver for device 2ca3:0020. djAI can set it up for you.",
         "",
         "Click below, confirm the Windows admin prompt (one time), then",
         "replug the goggles and try again."],
        color=C_WARN,
        buttons=(("Set up USB driver", "install_winusb"),
                 ("Replugged → try again", "retry")))),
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


def _pick_usb_py():
    """installer.py talks to the goggles over libusb/pyusb to enable ADB (the
    DUML handshake). The python.org framework Python runs this tkinter GUI, but
    when the app is launched from the Desktop .app (Finder/LaunchServices) its
    libusb backend fails to come up -- so DUML never runs and the app just waits
    forever. A Homebrew (or other non-framework) python with pyusb loads libusb
    reliably in that same context, so run the USB work with it when it's there;
    fall back to our own interpreter otherwise. Chosen once, at startup."""
    probe = ("import usb.backend.libusb1 as _l,sys;"
             "sys.exit(0 if _l.get_backend() else 3)")
    for cand in ("/opt/homebrew/bin/python3", "/usr/local/bin/python3"):
        if cand != PY and os.path.exists(cand):
            try:
                import subprocess as _sp
                if _sp.run([cand, "-c", probe], timeout=12,
                           stdout=_sp.DEVNULL, stderr=_sp.DEVNULL).returncode == 0:
                    return cand
            except Exception:
                pass
    return PY


USB_PY = _pick_usb_py()


def _tool_py_cmd():
    """Command prefix for helper tools that load native extensions (g3_mirror ->
    PIL). The universal framework python may have been launched under Rosetta
    (x86_64) from the Desktop .app, and would then inherit x86_64 and fail to
    import an arm64-only PIL. Force the Mac's NATIVE arch so the tool runs it.
    hw.optional.arm64 is 1 on Apple Silicon even under Rosetta, so this is right
    regardless of how the GUI itself was launched."""
    if sys.platform != "darwin":
        return PY
    try:
        import subprocess as _sp
        if _sp.run(["sysctl", "-n", "hw.optional.arm64"], timeout=3,
                   capture_output=True, text=True).stdout.strip() == "1":
            return "arch -arm64 " + PY
    except Exception:
        pass
    return PY


TOOLPY_CMD = _tool_py_cmd()

# Frozen bundle: there is no external python. Re-invoke our own binary as the
# interpreter (djai_app.py's --run-py), which carries pyusb/libusb + PIL. This
# overrides the dev-machine choices above (USB probe / Rosetta arch), which a
# self-contained native-arm64 bundle doesn't need.
if getattr(sys, "frozen", False):
    PY = '"%s" --run-py' % sys.executable
    USB_PY = PY
    TOOLPY_CMD = PY


def py_argv(script, *args):
    """argv LIST to run a bundled Python script as a subprocess -- in a frozen
    app (via djai_app.py's --run-py) or from a dev checkout. Unlike PY (a shell
    STRING with the flag baked in), this is a proper list for cmd steps that run
    with shell=False, so it needs no /bin/sh and works identically on Windows."""
    exe = sys.executable or "python3"
    if getattr(sys, "frozen", False):
        return [exe, "--run-py", str(script), *args]
    return [exe, str(script), *args]


# Hide the console window Windows would otherwise flash for a cleanup subprocess.
_NOWIN = {"creationflags": 0x08000000} if sys.platform == "win32" else {}


def _kill_proc_tree(proc, hard=False):
    """Terminate a child process AND its descendants, cross-platform.
    Windows: taskkill /T walks the whole tree, so a step's adb / --run-py /
    media children die with it (os.killpg does not exist there). POSIX: kill the
    process group the child leads (steps start with start_new_session=True)."""
    if not proc:
        return
    try:
        if sys.platform == "win32":
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                           timeout=6, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, **_NOWIN)
            return
        import signal
        os.killpg(os.getpgid(proc.pid),
                  signal.SIGKILL if hard else signal.SIGTERM)
    except Exception:
        try:
            proc.kill() if hard else proc.terminate()
        except Exception:
            pass


if _LOGF is not None:
    try:
        _LOGF.write("# GUI python : %s\n# USB  python : %s\n# tool python: %s\n"
                    % (PY, USB_PY, TOOLPY_CMD))
    except Exception:
        pass

# Readiness preflight for every device feature: each button first checks the
# goggle state and then does only what's missing, so the user never has to run a
# connect/activate step by hand.
#   1. ADB off (DJI resets it every boot)  -> enable it over DUML automatically.
#   2. djAI not active (SELinux still enforcing = goggles are stock after a
#      reboot) -> print the [djai-need-activate] marker and exit 7. The GUI sees
#      the marker and runs the guided activation (permissive + the one replug),
#      then continues to what the user clicked (see the readiness gate in finish).
#   3. Everything ready -> the feature runs straight away.
# If the goggles can't be reached at all it exits 1 and the GUI shows the usual
# replug/retry card. The watchdog guarantees no hang in any case.
# Self-healing DUML connect: up to 3 short tries (48 s each) with an adb-server
# reset between them, so a flaky Mac+DJI handshake that doesn't go through on the
# first try is retried automatically instead of hanging for the full timeout.
# Leaves ADB connected if any try succeeds. {PY} is the libusb-capable python.
CONNECT_TRIES = (
    'for t in 1 2; do '
    '[ "$(adb get-state 2>/dev/null)" = "device" ] && break; '
    'echo "[i] connecting over DUML (try $t/2)..."; '
    'adb kill-server >/dev/null 2>&1; '
    # Short enable: just long enough to send the DUML sequence; don't sit here.
    'perl -e "alarm 6; exec @ARGV" {PY} installer/installer.py --status --yes; '
    # The goggles re-enumerate as ADB but come up "offline"; bring them online
    # (no replug needed). Poll a few seconds for them to appear, reconnect ASAP.
    'for w in 1 2 3 4 5; do '
    '[ "$(adb get-state 2>/dev/null)" = "device" ] && break; '
    'adb devices 2>/dev/null | grep -qw offline && '
    'adb reconnect offline >/dev/null 2>&1; sleep 1; done; '
    '[ "$(adb get-state 2>/dev/null)" = "device" ] && break; '
    'adb kill-server >/dev/null 2>&1; '
    'done; '
)

# Dedicated connect (the status button / auto-connect use this): try hard, then
# say clearly whether it worked or a power-cycle is needed.
SELF_HEAL_CONNECT = (
    CONNECT_TRIES +
    'if [ "$(adb get-state 2>/dev/null)" = "device" ]; then echo "[djai-connected]"; '
    'exit 0; else echo "[djai-connect-failed] DUML handshake did not go through '
    'after 3 tries."; exit 7; fi'
)

ENSURE_READY = (
    CONNECT_TRIES +
    'adb get-state >/dev/null 2>&1 || { '
    'echo "[djai-connect-failed] Goggles not reachable over ADB after 3 tries."; '
    'exit 7; }; '
    'enf=$(adb shell getenforce 2>/dev/null | tr -d "\\r"); '
    'if [ "$enf" != "Permissive" ]; then '
    'echo "[djai-need-activate] goggles are stock (SELinux=$enf) - '
    'djAI not active yet."; exit 7; fi; '
    'echo "[i] djAI active (permissive) - continuing."'
)

# Install FROM main: the app and the on-goggles code are separate. The install
# buttons don't install whatever branch the app happens to run on -- they fetch
# the published goggles code from the repo's main branch (SkinyShark/djAI) and
# install THAT, so users always get the stable, latest stack. The ref is
# overridable with DJAI_REF for testing (e.g. DJAI_REF=HEAD or origin/develop).
# git fetch/archive run in the app's repo (cwd); then we install from a temp
# checkout of that ref. {PY} is substituted to the libusb python at runtime.
def STAGE_FROM_MAIN(run_cmd):
    return (
        'set -e; '
        # Test build (installer/.use_bundle present -> DJAI_REPO_ONLY=1): run the
        # goggles code shipped in the app, so a local build tests local changes
        # without going through main. Production builds skip this and fetch main.
        'if [ "$DJAI_REPO_ONLY" = 1 ] && [ -f "$DJAI_REPO/installer/installer.py" ]; then '
        'echo "[i] TEST build: using the goggles code bundled in the app"; '
        'cd "$DJAI_REPO"; ' + run_cmd + '; exit $?; fi; '
        'STAGE="$(mktemp -d)/djai"; mkdir -p "$STAGE"; OK=0; '
        # Default branch: a test build can bake installer/.stage_branch (e.g.
        # "develop") so the app pulls the goggles code from that branch instead
        # of main, without the user setting any env var. Production (main) builds
        # ship no marker -> DEFBR=main. DJAI_REF/DJAI_BRANCH still override.
        'DEFBR="$(cat "$DJAI_REPO/installer/.stage_branch" 2>/dev/null || echo main)"; '
        # Developer / source checkout: use git (fast, offline-capable, any ref).
        'if git rev-parse --git-dir >/dev/null 2>&1; then '
        'REF="${DJAI_REF:-origin/$DEFBR}"; '
        'echo "[i] getting the goggles code ($REF) from the repo..."; '
        'git fetch origin >/dev/null 2>&1 || echo "[i] fetch skipped - using cached $REF"; '
        'if git rev-parse --verify "$REF^{commit}" >/dev/null 2>&1 && '
        'git archive "$REF" | tar -x -C "$STAGE"; then '
        'echo "[i] using $REF @ $(git rev-parse --short "$REF")"; OK=1; fi; '
        # Bundled / turnkey app (no git repo): download the branch tarball.
        'else BR="${DJAI_BRANCH:-$DEFBR}"; '
        'echo "[i] downloading the latest goggles code ($BR) from GitHub..."; '
        'curl -fsSL "https://codeload.github.com/SkinyShark/djAI/tar.gz/refs/heads/$BR" '
        '| tar -xz -C "$STAGE" --strip-components=1 && OK=1; '
        'fi; '
        # Use the fetched copy; else fall back to the code shipped in the app
        # (DJAI_REPO) so install still works offline / if GitHub is unreachable.
        'if [ "$OK" = 1 ]; then cd "$STAGE"; '
        # The GitHub tarball carries source + scripts but NOT the compiled build
        # outputs (gitignored): SDR binaries (sdr/s2_*, libodji_boot.so) and the
        # UI mods (mods/build/*.so). Overlay the matching artifacts the app ships
        # for any that the download didn't provide.
        'if [ -n "$DJAI_REPO" ]; then for d in sdr mods/build; do '
        '[ -d "$DJAI_REPO/$d" ] || continue; mkdir -p "$d"; '
        'for f in "$DJAI_REPO/$d"/*; do [ -f "$f" ] || continue; '
        'b="$d/$(basename "$f")"; [ -e "$b" ] || cp "$f" "$b"; done; done; fi; '
        'elif [ -n "$DJAI_REPO" ] && [ -f "$DJAI_REPO/installer/installer.py" ]; then '
        'echo "[i] GitHub unreachable - using the goggles code bundled in the app."; '
        'cd "$DJAI_REPO"; '
        'else echo "[djai-stage-failed] could not get the goggles code (and none bundled)"; '
        'exit 9; fi; ' + run_cmd
    )


# Permanent install / uninstall dispatch. installer.py is already cross-platform
# (pyusb DUML + adb, bundled payload), so on Windows we run it straight from the
# bundle -- the only non-portable part was STAGE_FROM_MAIN's /bin/sh staging that
# fetches the goggles code from main (git/curl/tar), which cmd.exe cannot run.
# macOS keeps that staging, so its from-main install behaviour is unchanged;
# Windows installs the version the app ships, exactly like "Test analog" does.
if sys.platform == "win32":
    _INSTALL_RUN = {"cmd": py_argv(INSTALLER_PY, "--yes")}
    _UNINSTALL_RUN = {"cmd": py_argv(INSTALLER_PY, "--uninstall", "--yes")}
else:
    _INSTALL_RUN = {"shell": STAGE_FROM_MAIN("exec {PY} installer/installer.py --yes")}
    _UNINSTALL_RUN = {
        "shell": STAGE_FROM_MAIN("exec {PY} installer/installer.py --uninstall --yes")}


STEPS = {
    "auto_connect": {
        "label": "▶  Start analog (guided)  —  djAI onto the goggles",
        "needs_toolya": True,
        "seq": [
            "perl -e 'alarm 130; exec @ARGV' {PY} installer/installer.py --status --yes",
            'adb kill-server >/dev/null 2>&1; "{TOOLYA}" selinux permissive --yes; '
            'adb start-server >/dev/null 2>&1; sleep 2',
            # If ADB survived permissive, start djAI right away -- no replug, no
            # second DUML handshake (the fragile Mac+DJI step). Only if ADB really
            # dropped do we ask for the one replug (-> auto_deploy re-enables it).
            'adb reconnect >/dev/null 2>&1; sleep 1; '
            'if [ "$(adb get-state 2>/dev/null)" = "device" ]; then '
            'echo "[i] ADB still up after permissive - starting djAI directly '
            '(no replug needed)."; /bin/sh sdr/odji_analog_start.sh; '
            'echo "[djai-active-now]"; '
            'else echo "[need-replug] ADB dropped after permissive - '
            'one USB replug needed."; fi',
        ],
        "success": ["permissive"],
        "on_success": card(
            "ADB dropped after permissive — one replug needed",
            ["On these goggles the USB connection \"sticks\" once after this",
             "step — that's normal, not an error.",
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
        "shell": SELF_HEAL_CONNECT,
        "success": ["status", "firmware", "rf-state", "stock", "installed",
                    "djai-connected"],
        "on_success": card(
            "Goggles connected",
            ["ADB root is active. Continue with \"Test analog\" (no risk)",
             "or \"Install djAI\" (permanent)."],
            color=C_OK, buttons=(("OK", "dismiss"),), icon="✓"),
    },
    "ramtest": {
        "label": "2  Test analog  (RAM, no reboot)",
        "desc":  "Load djAI into RAM only. Nothing is written permanently.",
        # SELinux is Enforcing on stock goggles (and again after every reboot),
        # which blocks the volatile deploy even as root (mkdir -> Permission
        # denied). Set it Permissive via toolya first -- the same step the guided
        # start uses -- so "Test analog" works on its own instead of silently
        # needing the guided button. Permissive is RAM-only; a reboot restores it.
        "needs_toolya": True,
        # Cross-platform: a Python driver (sets SELinux Permissive via toolya,
        # then pushes the bundled payload + runs the goggles-side bring-up over
        # adb). Replaces the old /bin/sh host script so it runs on Windows too.
        "cmd": py_argv(ANALOG_DEPLOY, "start"),
        "success": ["session ready", "ready"],
        "on_success": card(
            "djAI is running (RAM)",
            ["On the goggles, open the normal DJI menu (top) and go to",
             "Status → Switch Aircraft → \"Analog FPV\" to start the analog feed.",
             "Then hold the stick UP (~0.7 s) for the djAI menu to pick",
             "band/channel. Selecting a DJI aircraft reverts to stock O4.",
             "",
             "Note: this does NOT survive a restart. For a permanent install,",
             "click \"Install djAI\" afterwards."],
            color=C_OK, buttons=(("OK", "dismiss"),)),
    },
    "ramstop": {
        "label": "Stop / revert (RAM)",
        "desc":  "Revert RF to stock O4 and restore the stock UI — no reboot.",
        # RAM sessions are volatile (a reboot already restores stock), but this
        # stops the running daemon and reverts RF + UI right away without a reboot.
        # Harmless if nothing is running (pkill || true). Not for /vendor installs:
        # those use Uninstall.
        "cmd": py_argv(ANALOG_DEPLOY, "stop"),
        "success": ["restored", "stock", "done"],
        "on_success": card(
            "Reverted to stock O4",
            ["The analog RAM session is stopped: RF is back to stock DJI O4",
             "digital and the stock UI is restored.",
             "",
             "Nothing was permanent — a reboot would do the same."],
            color=C_OK, buttons=(("OK", "dismiss"),), icon="✓"),
    },
    "install": {
        "label": "3  Install djAI  (permanent)",
        "desc":  "Write permanently to /vendor. Survives a restart.",
        **_INSTALL_RUN,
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
        "desc":  "Repair the permanent /vendor install (files, SELinux, crash guard).",
        "cmd":   py_argv(INSTALLER_PY, "--reinstall", "--yes"),
        "success": ["complete", "installed", "success", "repair"],
        "on_success": card(
            "Repaired — restart",
            ["Done. Restart the goggles once (menu or hold power)."],
            color=C_ACTION, buttons=(("Goggles restarted", "status"),
                                     ("Later", "dismiss"))),
    },
    "uninstall": {
        "label": "Uninstall  (100% stock)",
        "desc":  "Remove the permanent /vendor install, restore stock (not for RAM).",
        **_UNINSTALL_RUN,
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
        # ffplay gives a native GPU window but is optional: g3_mirror.py falls
        # back to a browser viewer without it. 'wants' = auto-download if hosted,
        # never block the step.
        "wants": ["ffplay"],
        "pre_clean": ('pkill -f "g3_mirror.py" 2>/dev/null; '
                      'pkill -f "ffplay -hide_banner" 2>/dev/null; '
                      'adb forward --remove tcp:15900 2>/dev/null; true'),
        "pre_shell": ENSURE_READY,
        # Mirror the goggles' DISPLAY through mod_display_hook.so's AG3N stream
        # (tools/g3_mirror.py), so it shows whatever is on screen: stock DJI O4
        # digital OR analog OR menus. Deliberately NOT ensure-live / live.mjpg
        # here: that path is analog-daemon-only and would force 'set-mode analog',
        # kicking an O4 flight out of digital. g3_mirror opens its own GPU ffplay
        # window and restores the goggles' auto-sleep on quit (Q / close window).
        # Local port 15900, not the default 5900: on macOS 5900 is taken by the
        # built-in Screen Sharing / VNC, which makes `adb forward` fail to bind.
        "shell":      '{TOOLPY} tools/g3_mirror.py --port 15900',
        "trust_rc": True,
        "stoppable": True,
        "end_is_success": True,
        "success": [],
        # Shown while the mirror runs, WITH a Stop button (the mirror may be a
        # browser tab when ffplay isn't present, so closing a window isn't always
        # possible -- the user must be able to stop it from here).
        "stop_card": card(
            "Watch live — running  (a video must be playing on the goggles)",
            ["This mirrors the goggle SCREEN, so you only see a picture if a",
             "video feed is running on the goggles right now:",
             "",
             "• O4 (digital):  power on your DJI drone/air unit and let it bind —",
             "  the DJI feed then appears automatically in the goggles.",
             "• Analog:  on the goggles open the normal DJI menu (top) and go to",
             "  Status → Switch Aircraft → \"Analog FPV\" to start the analog feed.",
             "  The djAI menu (hold the stick UP ~0.7 s) then picks band/channel.",
             "",
             "Stop it here, or close the mirror window / browser tab (or press Q)."],
            color=C_INFO,
            buttons=(("Stop live view", "stop_cast"),), icon="📺"),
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
        "pre_shell": ENSURE_READY,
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
    "video_wifi": {
        "label": "Goggles WiFi  (for watching the picture)",
        "desc":  "The WiFi the goggles join for “My WiFi network”.",
        "dialog_only": True,
    },
    "video_screen": {
        "label": "Computer screen to goggles  (PC → goggles, live)",
        "desc":  "Computer screen live into the goggles (eyepiece, up to 100 fps).",
        "needs": ["ffmpeg"],
        # Python port of eyepiece_start.sh (ep_run.py): cross-platform, so this
        # runs on Windows too -- it pushes the on-device bridge, forwards the EP
        # port and streams this computer's screen (gdigrab+libx264 on Windows,
        # avfoundation+videotoolbox on macOS). Needs analog/permissive already
        # running, so start "Test analog" (or "Start analog") first.
        "cmd": py_argv(EP_RUN),
        "trust_rc": True,
        "stoppable": True,
        # Stay in the djAI.app session so macOS names the screen-recording
        # permission "djAI" (not a detached "python3.12"). Stopped by pattern.
        "no_setsid": True,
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

# Windows has no /bin/sh, perl or pkill, so the steps written as shell strings
# above run there as installer/host_steps.py: same logic, same markers. macOS
# keeps its shell strings as they are.
if sys.platform == "win32":
    for _k, _argv in (("auto_connect", ["guided"]), ("auto_deploy", ["after-replug"]),
                      ("status", ["connect"]), ("video_pull", ["pull", "{PICK}", "{FMT}"])):
        STEPS[_k].pop("seq", None)
        STEPS[_k].pop("shell", None)
        STEPS[_k]["cmd"] = py_argv(HOST_STEPS, *_argv)
    for _k in ("video_live", "video_pull"):
        STEPS[_k]["pre_shell"] = py_argv(HOST_STEPS, "ready")
    # the mirror itself: no shell needed; leftovers are swept when the app closes
    STEPS["video_live"].pop("shell", None)
    STEPS["video_live"].pop("pre_clean", None)
    STEPS["video_live"]["cmd"] = py_argv(REPO / "tools" / "g3_mirror.py",
                                         "--port", "15900")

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
    root.title("djAI")
    root.configure(bg=C_BG)
    # Fit the window to the screen so the ACTIVITY log at the bottom is never
    # pushed off-screen. maxsize is the key bit: without it tkinter grows the
    # toplevel to its content's requested height (all tiles + a card), which runs
    # off the bottom of the screen and takes the log with it. Capping the height
    # forces the content to compress instead, keeping the pinned log visible.
    _scrh = root.winfo_screenheight()
    _winh = min(940, max(620, _scrh - 130))
    root.geometry(f"920x{_winh}+60+24")
    root.minsize(760, 460)
    root.maxsize(3000, _winh)

    # Fonts: the system UI face when available (San Francisco on macOS).
    fams = set(tkfont.families())
    UI_F = next((f for f in ("SF Pro Display", "Helvetica Neue", "Segoe UI",
                             "Inter", "Helvetica") if f in fams), "Helvetica")
    MONO_F = next((f for f in ("SF Mono", "Menlo", "Consolas",
                               "DejaVu Sans Mono") if f in fams), "Courier")
    # Sizes in PIXELS (negative): Tk makes a point 1 px on macOS but 1.33 px on
    # Windows, so point sizes made every text a third taller there and the page
    # had to scroll. In pixels both systems show the same layout.
    def _font(px, bold=False, family=None):
        return tkfont.Font(family=family or UI_F, size=-px,
                           weight="bold" if bold else "normal")
    f_h1   = _font(20, True)       # the wordmark in the header
    f_sub  = _font(12)
    f_btn  = _font(14, True)
    f_hero = _font(18, True)
    f_desc = _font(12)
    f_mono = _font(12, family=MONO_F)
    f_card = _font(13)
    f_cardt= _font(15, True)
    f_chip = _font(12, True)
    f_chipS = _font(10, True)
    f_sect = _font(11, True)
    f_glyph= _font(17, True)

    def _ls(f):
        return f.metrics("linespace")

    # Heights from the fonts, so a wider or taller system font never cuts text off.
    H_HERO   = 10 + _ls(f_hero) + 2 + _ls(f_desc) + 10       # title + one line
    H_TILE   = 10 + _ls(f_btn) + 2 + 2 * _ls(f_desc) + 10    # title + two lines
    H_TILE_C = max(40, _ls(f_btn) + 20)                      # compact: title only
    H_MINI   = max(38, 2 * _ls(f_desc) + 12)
    LOG_LINES, LOG_MIN = 5, 2       # the ACTIVITY log gives up lines down to LOG_MIN
    fit_st = {"compact": False, "pending": False}   # see fit()

    def _lines(text, font, width, most):
        """text wrapped to `width` px in at most `most` lines; a longer text ends
        in an ellipsis instead of running out of its tile."""
        lines, cur = [], ""
        for wd in (text or "").split():
            t = (cur + " " + wd).strip()
            if not cur or font.measure(t) <= width:
                cur = t
            else:
                lines.append(cur)
                cur = wd
        if cur:
            lines.append(cur)
        if len(lines) > most:
            lines = lines[:most]
            last = lines[-1]
            while last and font.measure(last + "…") > width:
                last = last[:-1]
            lines[-1] = last.rstrip() + "…"
        return "\n".join(lines)

    C_LINE  = "#21434d"   # hairline borders
    C_DEEP  = "#0b1d23"   # log / inset surfaces
    C_DIM   = "#5f8089"   # disabled text
    C_INK   = "#06161b"   # text on bright fills
    PAD = 26

    # shared run state
    q = queue.Queue()
    running = {"flag": False, "step": None, "buf": [], "proc": None,
               "stopped": False, "timed_out": False, "resume": None}

    def _step_timeout(step_key):
        """Seconds after which a step is auto-stopped so nothing hangs forever
        (e.g. goggles asleep / powered off / USB pulled). None = run until the
        user stops it (the live video tools)."""
        s = STEPS.get(step_key, {})
        if s.get("stoppable") or step_key == "video_live":
            return None           # user-ended live streams
        if step_key == "video_pull":
            return 900            # large clip pulls can be slow
        if step_key == "status":
            return 60             # self-heal connect = 2 short tries + recovery
        return 150                # connect / install / test: generous but bounded

    # ---- drawing helpers: everything rounded is drawn on a Canvas ---------
    def rrect(cv, x1, y1, x2, y2, r, **kw):
        r = max(0, min(r, (x2 - x1) / 2, (y2 - y1) / 2))
        pts = [x1 + r, y1, x2 - r, y1, x2, y1, x2, y1 + r, x2, y2 - r, x2, y2,
               x2 - r, y2, x1 + r, y2, x1, y2, x1, y2 - r, x1, y1 + r, x1, y1]
        return cv.create_polygon(pts, smooth=True, **kw)

    def _bg_of(w):
        try:
            return w.cget("bg")
        except Exception:
            return C_BG

    # Rounded pill button (tk.Button ignores colours on macOS Aqua).
    def clickable(parent, text, fg, bg, bg_hover, cmd, font=None,
                  anchor="w", padx=16, pady=9):
        font = font or f_btn
        w = font.measure(text) + 2 * padx + 4
        h = font.metrics("linespace") + 2 * pady
        cv = tk.Canvas(parent, width=w, height=h, bg=_bg_of(parent),
                       highlightthickness=0, bd=0, cursor="hand2")
        st = {"hover": False, "text": text, "fg": fg}

        def draw(_e=None):
            cv.delete("all")
            ww = max(cv.winfo_width(), w)
            rrect(cv, 1, 1, ww - 1, h - 1, h / 2,
                  fill=bg_hover if st["hover"] else bg, outline="")
            cv.create_text(ww / 2, h / 2, text=st["text"], font=font,
                           fill=st["fg"])
        cv._draw = draw
        cv._base_fg = fg
        cv._base_bg = bg

        def set_text(t):
            st["text"] = t; draw()
        cv.set_text = set_text
        cv.bind("<Configure>", draw)
        cv.bind("<Button-1>", lambda e: (None if running["flag"] else cmd()))
        cv.bind("<Enter>", lambda e: (st.update(hover=True), draw()))
        cv.bind("<Leave>", lambda e: (st.update(hover=False), draw()))
        return cv

    # ---- header: rounded app icon + wordmark, status pills on the right ----
    root._imgs = {}
    try:
        root._imgs["icon"] = tk.PhotoImage(file=str(ASSETS / "djai_icon.png"))
        root.iconphoto(True, root._imgs["icon"])
    except Exception:
        pass
    # One slim row: small logo, wordmark, subtitle, the status pills on the right.
    head = tk.Frame(root, bg=C_BG)
    head.pack(fill="x", padx=PAD, pady=(10, 6))
    try:
        try:
            from PIL import Image, ImageTk
            _im = Image.open(str(ASSETS / "djai_logo.png")).convert("RGBA")
            root._imgs["logo"] = ImageTk.PhotoImage(
                _im.resize((34, 34), Image.LANCZOS))
        except Exception:
            _im = tk.PhotoImage(file=str(ASSETS / "djai_logo.png"))
            root._imgs["logo"] = _im.subsample(2) if _im.height() > 48 else _im
        tk.Label(head, image=root._imgs["logo"], bg=C_BG, bd=0).pack(
            side="left", padx=(0, 10))
    except Exception:
        pass
    tk.Label(head, text="djAI", font=f_h1, fg=C_TEXT, bg=C_BG).pack(side="left")
    tk.Label(head, text="Analog FPV for Goggles 3" + ("   ·   DEMO" if DEMO else ""),
             font=f_sub, fg=C_MUTED, bg=C_BG).pack(side="left", padx=(10, 0),
                                                  pady=(3, 0))

    # ---- status pills -------------------------------------------------------
    chips = tk.Frame(head, bg=C_BG)
    chips.pack(side="right")
    chip_lbls = {}

    def make_chip(key, txt):
        cv = tk.Canvas(chips, height=22, width=10, bg=C_BG,
                       highlightthickness=0, bd=0)
        cv._st = {"text": txt, "color": C_DIM}

        def draw():
            cv.delete("all")
            w = f_chipS.measure(cv._st["text"]) + 30
            cv.config(width=w)
            rrect(cv, 1, 1, w - 1, 21, 10, fill=C_PANEL, outline=C_LINE)
            cv.create_oval(9, 7, 16, 14, fill=cv._st["color"], outline="")
            cv.create_text(23, 11, text=cv._st["text"], font=f_chipS,
                           fill=C_TEXT, anchor="w")
        cv._draw = draw
        draw()
        cv.pack(side="left", padx=(6, 0))
        chip_lbls[key] = cv

    for key, txt in (("adb", "ADB: ?"), ("selinux", "SELinux: ?"),
                     ("install", "Install: ?")):
        make_chip(key, txt)

    def set_chip(key, txt, color):
        cv = chip_lbls[key]
        cv._st.update(text=txt, color=C_DIM if color == C_MUTED else color)
        cv._draw()

    # ---- activity bar: moves while a step is running -----------------------
    bar = tk.Canvas(root, height=3, bg=C_PANEL, highlightthickness=0, bd=0)
    bar.pack(fill="x", padx=PAD, pady=(0, 6))
    bar_st = {"x": 0.0}

    def bar_tick():
        bar.delete("all")
        if running["flag"]:
            w = max(bar.winfo_width(), 1)
            seg = w * 0.22
            x = (bar_st["x"] % (w + seg)) - seg
            bar.create_rectangle(x, 0, x + seg, 3, fill=C_ACCENT, outline="")
            bar_st["x"] += max(6, w / 90)
        else:
            bar_st["x"] = 0.0
        root.after(33, bar_tick)

    # ---- scrollable content region -----------------------------------------
    # The card + step tiles live in a scrollable frame so the ACTIVITY log can
    # stay pinned below at a fixed height and always be visible, even when a
    # recovery card is shown. mid_wrap is packed LATER (after the log) so the log
    # keeps packing priority; a scrollbar appears only when the content overflows.
    mid_wrap = tk.Frame(root, bg=C_BG)
    mid_canvas = tk.Canvas(mid_wrap, bg=C_BG, highlightthickness=0, bd=0)
    mid_vsb = tk.Scrollbar(mid_wrap, orient="vertical",
                           command=mid_canvas.yview)
    mid_canvas.configure(yscrollcommand=mid_vsb.set)
    mid_canvas.pack(side="left", fill="both", expand=True)
    mid = tk.Frame(mid_canvas, bg=C_BG)
    _mid_win = mid_canvas.create_window((0, 0), window=mid, anchor="nw")

    def _mid_sync(_=None):
        mid_canvas.configure(scrollregion=mid_canvas.bbox("all"))
        mid_canvas.itemconfig(_mid_win, width=mid_canvas.winfo_width())
        need = mid.winfo_reqheight() > mid_canvas.winfo_height() + 1
        if need and not mid_vsb.winfo_ismapped():
            mid_vsb.pack(side="right", fill="y")
        elif not need and mid_vsb.winfo_ismapped():
            mid_vsb.pack_forget()
    # fit() (below, once the log exists) keeps the page free of scrolling
    hooks = {"fit": lambda: None}
    mid.bind("<Configure>", lambda e: (_mid_sync(), hooks["fit"]()))
    mid_canvas.bind("<Configure>", lambda e: (_mid_sync(), hooks["fit"]()))

    def _mid_wheel(e):
        # don't hijack the wheel while the pointer is over the ACTIVITY log
        w = root.winfo_containing(e.x_root, e.y_root)
        while w is not None:
            if w is log_fr:
                return
            w = getattr(w, "master", None)
        if mid.winfo_reqheight() > mid_canvas.winfo_height():
            mid_canvas.yview_scroll(-1 if e.delta > 0 else 1, "units")
    mid_canvas.bind_all("<MouseWheel>", _mid_wheel)

    # ---- action / status card (hidden until needed) ------------------------
    # Compact: icon and title on one line, the text flowed to the card's width,
    # the buttons in a column on the right. A short card then takes about the
    # room of the start button it stands in for.
    card_fr = tk.Frame(mid, bg=C_PANEL, highlightthickness=1,
                       highlightbackground=C_LINE)
    card_bar = tk.Frame(card_fr, bg=C_ACTION, width=5)
    card_bar.pack(side="left", fill="y")
    card_btns = tk.Frame(card_fr, bg=C_PANEL)
    card_btns.pack(side="right", padx=(8, 12), pady=10)
    card_in = tk.Frame(card_fr, bg=C_PANEL)
    card_in.pack(side="left", fill="both", expand=True)
    card_title = tk.Label(card_in, font=f_cardt, bg=C_PANEL, anchor="w",
                           justify="left")
    card_body = tk.Label(card_in, font=f_card, bg=C_PANEL, fg=C_TEXT,
                         anchor="w", justify="left")
    card_title.pack(fill="x", padx=(14, 4), pady=(10, 2))
    card_body.pack(fill="x", padx=(14, 4), pady=(0, 10))
    card_in.bind("<Configure>", lambda e: card_body.config(
        wraplength=max(200, e.width - 22)))

    def _flow(lines):
        """The card's lines were broken by hand for a narrow card: join them into
        paragraphs again, so the label wraps them to the real width. A blank line,
        or a line that starts with a bullet, an arrow or a number, starts a new
        paragraph."""
        out, cur = [], ""
        for ln in lines:
            t = " ".join(ln.split())
            if not t:
                if cur:
                    out.append(cur)
                cur = ""
            elif cur and t[0] not in "→•-–✓✗⚠(0123456789":
                cur += " " + t
            else:
                if cur:
                    out.append(cur)
                cur = t
        if cur:
            out.append(cur)
        return "\n".join(out)

    def hide_card():
        card_fr.pack_forget()
        if not hero_cv.winfo_ismapped():      # the big start button comes back
            hero_fr.config(height=H_HERO)
            hero_cv.pack(fill="x")
        hooks["fit"]()

    def show_card(c):
        if not c:
            hide_card(); return
        if _LOGF is not None:
            try:
                _LOGF.write("    [card] %s\n" % c.get("title", ""))
            except Exception:
                pass
        card_fr.config(highlightbackground=c["color"], highlightcolor=c["color"])
        card_bar.config(bg=c["color"])
        icon = c.get("icon")
        card_title.config(text=(icon + "  " if icon else "") + c["title"],
                          fg=c["color"])
        body = _flow(c["body"])
        card_body.config(text=body)
        if body:
            card_body.pack(fill="x", padx=(14, 4), pady=(0, 10), after=card_title)
        else:
            card_body.pack_forget()
        for w in card_btns.winfo_children():
            w.destroy()
        for i, (label, actkey) in enumerate(c["buttons"]):
            if i == 0:
                b = clickable(card_btns, label, C_INK, c["color"], C_TEXT,
                              lambda a=actkey: card_action(a),
                              anchor="center", padx=18, pady=6)
            else:
                b = clickable(card_btns, label, C_TEXT, C_PANEL2, "#27505b",
                              lambda a=actkey: card_action(a),
                              anchor="center", padx=18, pady=6)
            # card buttons must work while a step runs (Cancel / Stop)
            b.bind("<Button-1>", lambda e, a=actkey: card_action(a))
            b.pack(side="top", fill="x", pady=(0 if i == 0 else 6, 0))
        # the card is "what to do now": it takes the place of the start button
        hero_cv.pack_forget()
        hero_fr.config(height=1)
        card_fr.pack(fill="x", padx=PAD, pady=(0, 0), before=btns_fr)
        hooks["fit"]()

    # ---- step tiles ----------------------------------------------------------
    btns_fr = tk.Frame(mid, bg=C_BG)
    btns_fr.pack(side="top", fill="x", padx=PAD)
    step_buttons = {}

    # key -> (badge, title). The description comes from STEPS[key]["desc"].
    TILE_UI = {
        "auto_connect": ("▶", "Start analog"),
        "status":       ("1", "Connect & status"),
        "ramtest":      ("1", "Test analog"),
        "ramstop":      ("■", "Stop / revert (RAM)"),
        "install":      ("2", "Install djAI"),
        "reinstall":    ("↻", "Repair / reinstall"),
        "uninstall":    ("✕", "Uninstall"),
        "video_live":   ("◉", "Watch live"),
        "video_pull":   ("↓", "Get recordings"),
        "video_screen": ("→", "Screen to goggles"),
        "video_wifi":   ("≋", "Goggles WiFi"),
    }
    HERO_DESC = "Guided: connects the goggles and loads djAI. Nothing permanent."
    SHORT_DESC = {
        "ramstop": "Stop analog & revert to stock O4 — no reboot.",
        "video_live": "Mirror the goggle display to this computer.",
        "video_pull": "Download your DVR clips as MP4 or AVI.",
        "video_screen": "Show this computer's screen in the goggles.",
        "video_wifi": "Your WiFi, for sharing the picture from the goggles.",
    }

    def is_active(key):
        if not running["flag"]:
            return False
        s = running["step"]
        return s == key or (key == "auto_connect" and s == "auto_deploy")

    # Video features only work once djAI is actually on the goggles, so their
    # tiles stay LOCKED until a status / install / RAM-test run confirms djAI is
    # present. update_chips_from() flips this from the device output.
    VIDEO_KEYS = ("video_live", "video_pull", "video_screen", "video_wifi")
    gate = {"djai": False}

    def set_djai_present(v):
        v = bool(v)
        if gate["djai"] == v:
            return
        gate["djai"] = v
        for k in VIDEO_KEYS:
            b = step_buttons.get(k)
            if b is not None:
                b._draw()

    def make_tile(parent, key, kind="tile"):
        badge, title = TILE_UI.get(key, ("•", STEPS[key]["label"].strip()))
        desc = HERO_DESC if kind == "hero" else SHORT_DESC.get(
            key, STEPS[key].get("desc", ""))
        cv = tk.Canvas(parent, height={"hero": H_HERO, "tile": H_TILE,
                                       "mini": H_MINI}[kind],
                       bg=_bg_of(parent), highlightthickness=0, bd=0,
                       cursor="hand2")
        cv._kind = kind
        st = {"hover": False}

        def draw(_e=None):
            cv.delete("all")
            w = cv.winfo_width()
            if w < 20:
                return
            compact = kind == "tile" and fit_st["compact"]
            h = {"hero": H_HERO, "tile": H_TILE_C if compact else H_TILE,
                 "mini": H_MINI}[kind]
            busy = running["flag"]
            act = is_active(key)
            locked = (key in VIDEO_KEYS) and not gate["djai"]
            hov = st["hover"] and not busy and not locked
            danger = key == "uninstall"
            cv.config(cursor="arrow" if locked else "hand2")
            if kind == "hero":
                fill = C_PANEL2 if busy and not act else (
                    "#8fe3f4" if hov else C_ACCENT)
                rrect(cv, 1, 1, w - 1, h - 1, 18, fill=fill, outline="")
                ink = C_DIM if busy and not act else C_INK
                bs = h - 20                         # the dark badge, a square
                rrect(cv, 14, 10, 14 + bs, 10 + bs, 12, fill=ink, outline="")
                cv.create_text(14 + bs / 2, h / 2, text="…" if act else badge,
                               font=f_hero, fill=fill)
                tx = 14 + bs + 16
                y0 = (h - (_ls(f_hero) + 2 + _ls(f_desc))) / 2
                cv.create_text(tx, y0, anchor="nw", font=f_hero, fill=ink,
                               text="Working…" if act else title)
                cv.create_text(tx, y0 + _ls(f_hero) + 2, anchor="nw",
                               font=f_desc, fill=ink,
                               text=_lines(desc, f_desc, w - tx - 52, 1))
                if not busy:
                    cv.create_text(w - 28, h / 2, text="›", font=f_h1, fill=ink)
                return
            fill = C_PANEL2 if hov else C_PANEL
            line = (C_LINE if locked else
                    (C_ACCENT if act else (C_ERR if danger and hov else
                     (C_ACCENT2 if hov else C_LINE))))
            rrect(cv, 1, 1, w - 1, h - 1, 18, fill=fill, outline=line,
                  width=2 if act else 1)
            fg = C_DIM if (locked or (busy and not act)) else C_TEXT
            acc = C_DIM if (locked or (busy and not act)) else (
                C_ERR if danger else C_ACCENT)
            if kind == "mini":
                cv.create_text(24, h / 2, text=badge, font=f_glyph, fill=acc)
                cv.create_text(46, h / 2, anchor="w", font=f_btn, fill=fg,
                               text="Working…" if act else title)
                if desc:
                    x0 = 46 + f_btn.measure(title) + 16
                    if w - x0 > 160:
                        cv.create_text(x0, h / 2, anchor="w", font=f_desc,
                                       fill=C_DIM if busy else C_MUTED,
                                       text=_lines(desc, f_desc, w - x0 - 14, 2))
                return
            # badge on the left; title and (unless compact) two lines of text beside it
            bs = 28
            rrect(cv, 14, (h - bs) / 2, 14 + bs, (h + bs) / 2, 9, fill=C_DEEP,
                  outline="")
            cv.create_text(14 + bs / 2, h / 2, text="…" if act else badge,
                           font=f_glyph, fill=acc)
            tx = 14 + bs + 12
            ttl = "Working…" if act else title
            if compact:
                cv.create_text(tx, h / 2, anchor="w", font=f_btn, fill=fg,
                               text=ttl)
                return
            text = _lines("Locked — install or start djAI first" if locked
                          else desc, f_desc, w - tx - 12, 2)
            n = text.count("\n") + 1 if text else 0
            y0 = (h - (_ls(f_btn) + (2 + n * _ls(f_desc) if n else 0))) / 2
            cv.create_text(tx, y0, anchor="nw", font=f_btn, fill=fg, text=ttl)
            if text:
                cv.create_text(tx, y0 + _ls(f_btn) + 2, anchor="nw", font=f_desc,
                               fill=C_DIM if (locked or (busy and not act))
                               else C_MUTED, text=text)

        def _on_click(_e):
            if running["flag"]:
                return
            if (key in VIDEO_KEYS) and not gate["djai"]:
                show_card(card(
                    "Install or start djAI first",
                    ["The video features need djAI on the goggles.",
                     "",
                     "Run “Test analog (RAM)” or “Install djAI”, then",
                     "press “Check status”. These buttons unlock once",
                     "djAI is detected on the goggles."],
                    color=C_WARN,
                    buttons=(("Check status", "status"), ("OK", "dismiss"))))
                return
            if STEPS[key].get("dialog_only"):
                ask_goggles_wifi()
                return
            run_step(key)

        cv._draw = draw
        cv.bind("<Configure>", draw)
        cv.bind("<Button-1>", _on_click)
        cv.bind("<Enter>", lambda e: (st.update(hover=True), draw()))
        cv.bind("<Leave>", lambda e: (st.update(hover=False), draw()))
        step_buttons[key] = cv
        return cv

    def section(text):
        tk.Label(btns_fr, text=text.upper(), font=f_sect, fg=C_ACCENT2,
                 bg=C_BG, anchor="w").pack(fill="x", pady=(10, 4))

    def tile_row(keys, kind="tile"):
        row = tk.Frame(btns_fr, bg=C_BG)
        row.pack(fill="x")
        for i, k in enumerate(keys):
            row.columnconfigure(i, weight=1, uniform="t")
            make_tile(row, k, kind).grid(
                row=0, column=i, sticky="ew",
                padx=(0 if i == 0 else 6, 0 if i == len(keys) - 1 else 6))
        return row

    hero_fr = tk.Frame(btns_fr, bg=C_BG, height=H_HERO)
    hero_fr.pack(fill="x")
    hero_cv = make_tile(hero_fr, "auto_connect", "hero")
    hero_cv.pack(fill="x")
    section("Test — RAM only (a reboot undoes everything)")
    tile_row(("ramtest", "ramstop"))
    section("Install — permanent (writes /vendor)")
    tile_row(("install",))
    tk.Frame(btns_fr, bg=C_BG, height=6).pack()
    tile_row(("reinstall", "uninstall"), "mini")
    section("Video")
    tile_row(("video_live", "video_pull", "video_screen"))
    tk.Frame(btns_fr, bg=C_BG, height=6).pack()
    tile_row(("video_wifi",), "mini")

    # ---- log --------------------------------------------------------------
    log_fr = tk.Frame(root, bg=C_BG)
    # Pin the ACTIVITY log as a fixed-height band at the very bottom so it is
    # ALWAYS visible. btns_fr above it takes the remaining space and is squeezed
    # first when a card appears; the log keeps its fixed height (log_txt height).
    log_fr.pack(side="bottom", fill="x", expand=False, padx=PAD, pady=(2, 12))
    # Now that the log has claimed the bottom, let the scrollable content fill
    # the rest of the window above it.
    mid_wrap.pack(side="top", fill="both", expand=True, padx=0, pady=(0, 0))
    loghdr = tk.Frame(log_fr, bg=C_BG)
    loghdr.pack(fill="x", pady=(8, 4))
    tk.Label(loghdr, text="ACTIVITY", font=f_sect, fg=C_ACCENT2,
             bg=C_BG, anchor="w").pack(side="left")
    def copy_log():
        try:
            root.clipboard_clear()
            root.clipboard_append(log_txt.get("1.0", "end-1c"))
            copy_btn.set_text("Copied ✓")
            root.after(1200, lambda: copy_btn.set_text("Copy log"))
        except Exception:
            pass
    copy_btn = clickable(loghdr, "Copy log", C_TEXT, C_PANEL2, "#27505b",
                         copy_log, font=f_chip, anchor="center",
                         padx=14, pady=4)
    copy_btn.bind("<Button-1>", lambda e: copy_log())   # works while running
    copy_btn.pack(side="right")
    log_box = tk.Frame(log_fr, bg=C_DEEP, highlightthickness=1,
                       highlightbackground=C_LINE)
    log_box.pack(fill="both", expand=True)
    log_txt = tk.Text(log_box, bg=C_DEEP, fg=C_TEXT, font=f_mono,
                      relief="flat", wrap="word", height=LOG_LINES,
                      insertbackground=C_TEXT, padx=12, pady=8,
                      spacing1=1, spacing3=1, highlightthickness=0, bd=0)
    log_txt.pack(fill="both", expand=True)
    log_txt.config(state="disabled")
    log_txt.tag_config("ok", foreground=C_OK)
    log_txt.tag_config("warn", foreground=C_WARN)
    log_txt.tag_config("err", foreground=C_ERR)
    log_txt.tag_config("info", foreground=C_MUTED)

    # ---- no scrolling: fit the page into the window ------------------------
    # When the page is taller than the window (a long card, a short screen), the
    # ACTIVITY log gives up lines (down to LOG_MIN), then the big tiles drop their
    # second line. When room frees up (the card goes), both come back. The
    # scrollbar stays only as the very last resort.
    def set_compact(v):
        if fit_st["compact"] == v:
            return
        fit_st["compact"] = v
        for cv in step_buttons.values():
            if getattr(cv, "_kind", "") == "tile":
                cv.config(height=H_TILE_C if v else H_TILE)
                cv._draw()

    def fit():
        """Worked out afresh each time, so nothing depends on what came before:
        full tiles if they fit with the log at LOG_MIN lines, else compact tiles;
        the log gets every whole line of room that is left."""
        fit_st["pending"] = False
        try:
            root.update_idletasks()
            line = _ls(f_mono) + 2               # + spacing1 + spacing3
            gain = 3 * (H_TILE - H_TILE_C)       # three rows of big tiles
            lines = int(log_txt.cget("height"))
            room = mid_canvas.winfo_height() + (lines - LOG_MIN) * line
            need = mid.winfo_reqheight() + (gain if fit_st["compact"] else 0)
            compact = need > room
            if compact:
                need -= gain
            set_compact(compact)
            log_txt.config(height=LOG_MIN + max(0, room - need) // line)
            root.update_idletasks()
            _mid_sync()
        except Exception:
            pass

    def schedule_fit():
        if not fit_st["pending"]:
            fit_st["pending"] = True
            root.after_idle(fit)
    hooks["fit"] = schedule_fit

    def log(line, tag=None):
        if _LOGF is not None:
            try:
                _LOGF.write(line + "\n")
            except Exception:
                pass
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
        # Install state + video lock. Check removal/stock signals FIRST so an
        # "installed" substring elsewhere in the output (the status line prints
        # "not installed", and the uninstall banner mentions uninstall) can't
        # wrongly keep djAI "present" and leave the video tiles unlocked.
        if ("uninstall complete" in low or "factory stock" in low
                or "nothing to uninstall" in low or "install: stock" in low
                or "not installed" in low
                or ("restored" in low and "stock" in low)):
            set_chip("install", "Install: Stock", C_MUTED)
            set_djai_present(False)
        elif "installed" in low or "installation complete" in low:
            set_chip("install", "Install: djAI", C_OK)
            set_djai_present(True)
        # A live RAM session makes djAI usable for video even without a permanent
        # install -> unlock the video tiles on a Session-Ready / analog-RF signal.
        elif "session ready" in low or "rf-state: analog" in low:
            set_djai_present(True)

    # ---- worker -----------------------------------------------------------
    # toolya path (SELinux permissive). Never hard-coded in the repo (stays out
    # of what we publish). Resolved automatically so it is correct on an end
    # user's machine without any per-machine config:
    #   1. $ODJI_TOOLYA (explicit override)
    #   2. installer/local.conf (developer convenience, git-ignored)
    #   3. bundled with the app/repo at a predictable path (turnkey installs put
    #      it here) or the usual place a user's dji-goggles3-pc-display lives
    #   4. anything named "toolya" on PATH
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
        home = Path.home()
        # On Windows the binary is toolya.exe; try that suffix first, then bare.
        _sfx = (".exe", "") if sys.platform == "win32" else ("",)
        for cand in (
            REPO / "tools" / "bin" / "toolya",      # bundled with the app
            REPO / "vendor" / "toolya",
            REPO / "toolya",
            home / "goggles3-community" / "dji-goggles3-pc-display" / "bin" / "toolya",
            home / "dji-goggles3-pc-display" / "bin" / "toolya",
            home / "Downloads" / "dji-goggles3-pc-display" / "bin" / "toolya",
        ):
            for _s in _sfx:
                c = cand.parent / (cand.name + _s)
                if c.exists():
                    return str(c)
        return shutil.which("toolya") or shutil.which("toolya.exe") or ""
    toolya_path = resolve_toolya()
    run_env = dict(os.environ)
    # The goggles code shipped inside the app (bundle) / repo (dev): STAGE_FROM_MAIN
    # falls back to it when GitHub can't be reached.
    run_env["DJAI_REPO"] = str(REPO)
    # Test builds carry installer/.use_bundle -> run the bundled goggles code
    # directly instead of downloading main (tests local changes before they ship).
    if (HERE / ".use_bundle").exists():
        run_env["DJAI_REPO_ONLY"] = "1"
    if toolya_path:
        run_env["ODJI_TOOLYA"] = toolya_path
    # Extra safety for libusb discovery (used if USB_PY falls back to the
    # framework python): point the dynamic loader at the usual libusb locations.
    _dyld = [p for p in ("/opt/homebrew/lib", "/usr/local/lib") if os.path.isdir(p)]
    # Frozen bundle: the libusb dylib sits at the top of _MEIPASS -- let the
    # dynamic loader (and pyusb's find_library) see it for the --run-py subprocess.
    if getattr(sys, "frozen", False):
        _mei = getattr(sys, "_MEIPASS", "")
        if _mei and os.path.isdir(_mei):
            _dyld.insert(0, _mei)
    # Prefer binaries we ship (adb, ffmpeg, ffplay, git, toolya) and our libusb,
    # so a bundled / turnkey install works even when the user has none of them on
    # PATH. Looks in the frozen app bundle (PyInstaller _MEIPASS/bin) and in the
    # repo's bin dirs; harmless (skipped) when those don't exist, e.g. in dev.
    _bin_dirs = []
    if _deps is not None:
        _bin_dirs.append(str(_deps.bin_dir()))   # per-user downloaded components
    if getattr(sys, "frozen", False):
        _bin_dirs.append(os.path.join(getattr(sys, "_MEIPASS", ""), "bin"))
    _bin_dirs += [str(REPO / "bin"), str(REPO / "tools" / "bin")]
    _bin_dirs = [d for d in _bin_dirs if d and os.path.isdir(d)]
    if _bin_dirs:
        run_env["PATH"] = os.pathsep.join(_bin_dirs + [run_env.get("PATH", "")])
        _dyld = [os.path.join(d, "lib") for d in _bin_dirs
                 if os.path.isdir(os.path.join(d, "lib"))] + _dyld
    if _dyld:
        prev = run_env.get("DYLD_FALLBACK_LIBRARY_PATH", "")
        run_env["DYLD_FALLBACK_LIBRARY_PATH"] = ":".join(
            _dyld + ([prev] if prev else []))

    def _run_one(spec, is_shell, buf, new_session=True):
        """Run one command (list or shell string), stream it, return rc.
        Starts a new session (default) so a step can be stopped by killing the
        whole process group. The screen cast runs with new_session=False so it
        stays in the djAI.app session -- macOS then attributes screen recording
        to "djAI", not a detached "python3.12"; it's stopped by pattern instead."""
        proc = subprocess.Popen(
            spec, shell=is_shell, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, bufsize=1, cwd=str(REPO),
            env=run_env, start_new_session=new_session, **_NOWIN)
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
                 .replace("{TOOLYA}", toolya_path)
                 .replace("{TOOLPY}", TOOLPY_CMD)  # native-arch python: PIL (g3_mirror)
                 .replace("{PY}", USB_PY)       # libusb python: installer.py / DUML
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
            # Auto-provision helper binaries this step needs but that aren't
            # present yet (adb/ffmpeg/ffplay/toolya). One-time download +
            # SHA-256 verify into the per-user bin dir (already on run_env PATH).
            # Only installable components are fetched; a hard-missing one still
            # falls to the guidance card from run_step's pre-flight check.
            if _deps is not None:
                # adb is needed by every goggles step (connect/install/video) but
                # isn't in any step's needs list, and a fresh Mac has no Homebrew
                # adb to fall back on -- so ensure it unconditionally (downloaded
                # once, then found on PATH by the GUI and installer.py's find_adb).
                _want = ["adb"] + list(step.get("needs", [])) + list(step.get("wants", []))
                # toolya: only if the app hasn't already resolved one (bundled /
                # local / PATH) -- avoids re-downloading what we ship.
                if step.get("needs_toolya") and not toolya_path:
                    _want.append("toolya")
                # MP4 download re-encodes with ffmpeg; the step itself lists no
                # needs (AVI works without it), so ask for it only in that case.
                if step_key == "video_pull" and running.get("fmt") == "mp4":
                    _want.append("ffmpeg")
                for _bin in _want:
                    if not _deps.have(_bin) and _deps.can_install(_bin):
                        q.put(("line", f"[i] getting {_bin} (one-time download)…"))
                        if not _deps.install_for(
                                _bin, log=lambda l: q.put(("line", l))):
                            q.put(("line", f"[!] could not install {_bin}"))
            # Optional cleanup first: turn off this feature's own leftovers from
            # an earlier run (a stale mirror/cast/ffplay that would clash). Always
            # runs, result ignored.
            if step.get("pre_clean"):
                _run_one(_subst(step["pre_clean"]), True, buf)
            # Optional pre-step (e.g. append live-start). If it fails, stop here
            # so its error (e.g. "no devices") drives the recovery card.
            if step.get("pre_shell"):
                pre = step["pre_shell"]       # a shell string, or an argv list (Windows)
                rc = (_run_one([_subst(a) for a in pre], False, buf)
                      if isinstance(pre, list) else _run_one(_subst(pre), True, buf))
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
                rc = _run_one(_subst(step["shell"]), True, buf,
                              new_session=not step.get("no_setsid"))
            else:
                rc = _run_one([_subst(a) for a in step["cmd"]], False, buf)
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
            b.config(cursor="hand2" if enabled else "watch")
            b._draw()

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

    def ask_goggles_wifi():
        """Name and password of the WiFi the goggles join when "Share my picture"
        is set to "My WiFi network". Written to the goggles only (wifi/join.conf),
        handed over on stdin, never on a command line or in the log."""
        dlg = tk.Toplevel(root)
        dlg.title("Goggles WiFi")
        dlg.configure(bg=C_PANEL)
        dlg.transient(root)
        dlg.resizable(False, False)
        tk.Label(dlg, text="Your WiFi for the goggles", font=f_cardt, fg=C_ACCENT,
                 bg=C_PANEL).pack(padx=26, pady=(20, 4))
        tk.Label(dlg, text="In the goggles: Video › Share my picture › My WiFi network.\n"
                           "Then open the address the goggles show, on any phone or computer\n"
                           "in this WiFi. 2.4 GHz is best: it keeps clear of the analog band.",
                 font=f_card, fg=C_MUTED, bg=C_PANEL, justify="center").pack(
                     padx=26, pady=(0, 12))
        fields = {}
        for lbl, key, secret in (("WiFi name", "ssid", False), ("Password", "psk", True)):
            r = tk.Frame(dlg, bg=C_PANEL)
            r.pack(fill="x", padx=26, pady=3)
            tk.Label(r, text=lbl, width=10, anchor="w", font=f_card, fg=C_TEXT,
                     bg=C_PANEL).pack(side="left")
            e = tk.Entry(r, show="•" if secret else "", font=f_card, width=28)
            e.pack(side="left", fill="x", expand=True)
            fields[key] = e
        msg = tk.Label(dlg, text="", font=f_card, fg=C_WARN, bg=C_PANEL)
        msg.pack(padx=26, pady=(6, 0))
        row = tk.Frame(dlg, bg=C_PANEL)
        row.pack(padx=22, pady=(8, 20))

        def save():
            ssid = fields["ssid"].get().strip()
            psk = fields["psk"].get()
            bad = any(c in ssid + psk for c in '"\\\n\r')
            if not ssid or len(ssid) > 32 or bad or (psk and not 8 <= len(psk) <= 63):
                msg.config(text="Name 1–32 letters, password 8–63 (or none), no quotes.")
                return
            dlg.destroy()

            def _write():
                try:
                    # bytes, not text: on Windows a text pipe turns every \n into
                    # \r\n, and the goggles would read the name with a \r on the end
                    r = subprocess.run(
                        ["adb", "shell", "mkdir -p /data/local/tmp/odji/wifi && "
                         "umask 077 && cat > /data/local/tmp/odji/wifi/join.conf && echo SAVED"],
                        input=f"ssid={ssid}\npsk={psk}\n".encode("utf-8"),
                        capture_output=True, timeout=10, env=run_env, **_NOWIN)
                    ok = b"SAVED" in (r.stdout or b"")
                except Exception:
                    ok = False
                root.after(0, lambda: log(
                    f"✓ goggles WiFi set to “{ssid}”" if ok else
                    "✗ could not reach the goggles: is the cable in?", "ok" if ok else "err"))
            threading.Thread(target=_write, daemon=True).start()

        b = clickable(row, "Save on the goggles", "#06161b", C_ACCENT, C_ACCENT2, save,
                      anchor="center", padx=24, pady=8)
        b.pack(side="left", padx=6)
        clickable(row, "Cancel", C_TEXT, C_PANEL2, "#27505b", dlg.destroy,
                  anchor="center", padx=24, pady=8).pack(side="left", padx=6)
        dlg.protocol("WM_DELETE_WINDOW", dlg.destroy)
        dlg.update_idletasks()
        x = root.winfo_rootx() + (root.winfo_width() - dlg.winfo_width()) // 2
        y = root.winfo_rooty() + 130
        dlg.geometry(f"+{max(x, 0)}+{max(y, 0)}")
        dlg.grab_set()
        fields["ssid"].focus_set()

    def confirm_ready(step_key):
        """Modal shown before any goggles-writing step: the user must affirm the
        goggles run the current tested firmware AND carry no other analog mod,
        before anything is deployed. Returns True to proceed, False to cancel.
        The firmware version is deliberately NOT named here."""
        dlg = tk.Toplevel(root)
        dlg.title("Quick check")
        dlg.configure(bg=C_PANEL)
        dlg.transient(root)
        dlg.resizable(False, False)
        result = {"ok": False}
        tk.Label(dlg, text="Before continuing", font=f_cardt, fg=C_ACCENT,
                 bg=C_PANEL).pack(padx=26, pady=(20, 6))
        tk.Label(dlg,
                 text="Please confirm both are true:\n\n"
                      "•  Your goggles run the current tested firmware\n"
                      "    (the version this release was built for).\n\n"
                      "•  The goggles are clean — no other analog mod is\n"
                      "    installed. If one is, uninstall it with its own\n"
                      "    tool and reboot to stock first.\n\n"
                      "Continue only if both are true.",
                 font=f_card, fg=C_MUTED, bg=C_PANEL, justify="left").pack(
                     padx=26, pady=(0, 16))
        row = tk.Frame(dlg, bg=C_PANEL)
        row.pack(padx=22, pady=(0, 20))

        def done(v):
            result["ok"] = v
            dlg.destroy()

        clickable(row, "Yes — both are true", "#06161b", C_ACCENT, C_ACCENT2,
                  lambda: done(True), anchor="center", padx=22, pady=8).pack(
                      side="left", padx=6)
        clickable(row, "Cancel", C_TEXT, C_PANEL2, "#27505b",
                  lambda: done(False), anchor="center", padx=22, pady=8).pack(
                      side="left", padx=6)
        dlg.protocol("WM_DELETE_WINDOW", dlg.destroy)
        dlg.update_idletasks()
        x = root.winfo_rootx() + (root.winfo_width() - dlg.winfo_width()) // 2
        y = root.winfo_rooty() + 130
        dlg.geometry(f"+{max(x, 0)}+{max(y, 0)}")
        dlg.grab_set()
        root.wait_window(dlg)
        return result["ok"]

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
            if step_key == "ramtest" and not ANALOG_DEPLOY.exists():
                show_card(card("RAM deploy missing",
                               [f"Expected: {ANALOG_DEPLOY}"],
                               color=C_ERR, buttons=(("OK", "dismiss"),)))
                return
            if step.get("needs_toolya") and not toolya_path \
                    and not (_deps and _deps.can_install("toolya")):
                show_card(card(
                    "toolya not found",
                    ["SELinux permissive needs \"toolya\".",
                     "",
                     "Set ODJI_TOOLYA=/path/to/toolya, or add to",
                     "installer/local.conf:  TOOLYA=/path/to/toolya"],
                    color=C_WARN, buttons=(("OK", "dismiss"),)))
                return
            for binname in step.get("needs", []):
                have = bool(_deps.have(binname)) if _deps \
                    else (shutil.which(binname) is not None)
                if not have and not (_deps and _deps.can_install(binname)):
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
        # Pre-run safety confirm for the two goggles-writing paths: the user must
        # affirm the goggles are on the current tested firmware AND clean (no other
        # analog mod) before anything is deployed. Belt-and-suspenders -- installer.py
        # and the RAM script also gate firmware / clean-state on the device itself.
        if step_key in ("install", "ramtest") and not DEMO:
            if not confirm_ready(step_key):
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
            _have_ff = bool(_deps.have("ffmpeg")) if _deps \
                else (shutil.which("ffmpeg") is not None)
            if fmt == "mp4" and not _have_ff \
                    and not (_deps and _deps.can_install("ffmpeg")):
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
        running["no_setsid"] = bool(STEPS[step_key].get("no_setsid"))
        # A fresh user-initiated step clears any pending "resume after activate".
        # The activation steps keep it so the feature can continue afterwards.
        if step_key not in ("auto_connect", "auto_deploy"):
            running["resume"] = None
        set_buttons_enabled(False)
        log("", None)
        log(f"▶ {STEPS[step_key]['label'].strip()}", "info")
        threading.Thread(target=worker, args=(step_key,), daemon=True).start()
        if STEPS[step_key].get("stoppable"):
            show_card(STEPS[step_key].get("stop_card") or card(
                "Screen cast running",
                ["Your computer screen is now live in the goggles.",
                 "",
                 "Stop it here, press BACK on the goggles, or just unplug",
                 "USB — any of these restores the normal goggles view."],
                color=C_ACTION,
                buttons=(("Stop screen cast", "stop_cast"),)))
        elif STEPS[step_key].get("start_card"):
            # e.g. Watch live: tell the user up front that a video feed must be
            # playing on the goggles (and which / where). It ends by closing the
            # mirror window, so no Cancel offer here.
            show_card(STEPS[step_key]["start_card"])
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
        # ---- Readiness gate -------------------------------------------------
        # A feature's preflight reported djAI isn't active yet (goggles are stock
        # after a reboot). Don't fail: run the guided activation now, then come
        # back to what the user clicked. The single USB replug is the only manual
        # step -- everything else the app does by itself.
        if ("[djai-need-activate]" in output and not running.get("stopped")
                and step_key not in ("auto_connect", "auto_deploy")):
            running["resume"] = step_key
            log("djAI isn't active yet (goggles are stock after a reboot) — "
                "activating it first, then continuing automatically.", "warn")
            hide_card()
            root.after(400, lambda: run_step("auto_connect"))
            return
        # ---- Activation without replug --------------------------------------
        # auto_connect found ADB still alive after permissive and started djAI
        # directly. No replug, no second DUML handshake -> continue straight on.
        if (step_key == "auto_connect" and not running.get("stopped")
                and "[djai-active-now]" in output):
            done = card(
                "djAI is running",
                ["djAI is active on the goggles — no replug was needed.",
                 "Set the analog source in the djAI menu."],
                color=C_OK, buttons=(("OK", "dismiss"),))
            if running.get("resume"):
                r = running["resume"]
                running["resume"] = None
                log(f"✓ djAI active (no replug) — continuing to: "
                    f"{STEPS[r]['label'].strip()}", "ok")
                show_card(done)
                root.after(1200, lambda rr=r: run_step(rr))
                return
            log("✓ djAI active (no replug needed)", "ok")
            show_card(done)
            return
        # Uninstall on goggles with no permanent install (e.g. after only a RAM
        # test): the backend touches nothing and emits this marker. Show a clear
        # card instead of the misleading "Uninstalled — restored" success card.
        if "[djai-nothing-installed]" in output and not running.get("stopped"):
            show_card(card(
                "Nothing to uninstall",
                ["No permanent djAI install was found — /vendor was not touched.",
                 "",
                 "A RAM test writes nothing permanent: just restart the goggles,",
                 "or use “Stop / revert (RAM)” to end it right away."],
                color=C_OK, buttons=(("OK", "dismiss"),), icon="✓"))
            return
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
        # ---- Continue to the originally requested feature after activation ---
        if step_key == "auto_deploy" and ok and running.get("resume"):
            r = running["resume"]
            running["resume"] = None
            log(f"djAI is active — continuing to: {STEPS[r]['label'].strip()}",
                "ok")
            show_card(c)                      # briefly show "djAI running"
            root.after(1200, lambda rr=r: run_step(rr))
            return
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
        # The screen cast runs IN the app's own session (so macOS names the
        # permission "djAI"), so we must NOT kill its process group -- that is the
        # GUI's group. Kill the cast tree by pattern instead: ep_send's TERM
        # handler stops ffmpeg, and eyepiece_start.sh's trap restores the goggles.
        if running.get("no_setsid") and sys.platform != "win32":
            def _sweep(sig):
                subprocess.run(
                    'pkill -%s -f "eyepiece_start.sh"; '
                    'pkill -%s -f "ep_send.py"; '
                    'pkill -%s -f "ffmpeg -hide_banner -loglevel error -f avfoundation"'
                    % (sig, sig, sig),
                    shell=True, env=run_env, timeout=5,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                _sweep("TERM")
            except Exception:
                pass
            root.after(2500, lambda: _sweep("KILL"))  # harmless if already gone
            return
        _kill_proc_tree(proc)

        def _hard():
            p = running.get("proc")
            if p and p.poll() is None:
                _kill_proc_tree(p, hard=True)
        root.after(2500, _hard)

    # ---- card button actions ---------------------------------------------
    def _install_winusb_driver():
        """Windows only: auto-install the WinUSB driver on the goggles' DUML
        interface (2ca3:0020, MI_04) via the bundled wdi-simple.exe, elevated
        through one UAC prompt -- so the user never needs Zadig. No-op and
        untouched on macOS/Linux."""
        if sys.platform != "win32":
            return
        import ctypes
        wdi = ASSETS / "win" / "wdi-simple.exe"
        if not wdi.exists():
            log("✗ USB driver helper is missing from this build.", "err")
            return
        # -t 0 = WinUSB, -i 4 = interface MI_04 (the DUML bulk endpoints).
        args = '-n "DJI Goggles 3 DUML" -v 0x2CA3 -p 0x0020 -i 4 -t 0'
        log("Installing the WinUSB driver — confirm the Windows admin prompt…",
            "info")
        try:
            # ShellExecuteW with the "runas" verb raises the UAC elevation
            # prompt; returns an HINSTANCE > 32 on success (launch only).
            r = int(ctypes.windll.shell32.ShellExecuteW(
                None, "runas", str(wdi), args, str(wdi.parent), 1))
        except Exception as exc:
            log("✗ could not start the driver installer: %s" % exc, "err")
            return
        if r <= 32:
            log("Driver setup was cancelled (nothing was changed).", "warn")
        else:
            log("Driver installer is running. When it says done, replug the "
                "goggles and click \"Replugged → try again\".", "ok")

    def card_action(actkey):
        if actkey == "dismiss":
            hide_card()
        elif actkey == "install_winusb":
            _install_winusb_driver()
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
    log("Connect the goggles over USB-C and click \"Start analog\".",
        "info")
    if DEMO:
        log("DEMO mode: nothing is actually run; the steps show simulated "
            "output so you can see every help card.", "warn")
    if not DEMO and shutil.which("adb") is None:
        log("[!] 'adb' not found in PATH. installer.py also looks for adb in "
            "standard paths; if a step fails, install adb "
            "(Android platform-tools).", "warn")

    # ---- live USB/ADB connection watch -----------------------------------
    # So the app notices on its own when the goggles are unplugged or plugged
    # back in -- without the user running anything. Three states:
    #   device  = on ADB (connected)
    #   present = physically on USB but ADB not enabled (e.g. just replugged,
    #             still in DUML mode)
    #   absent  = not on USB at all
    conn_state = {"v": None}

    usb_be = {}

    def _goggles_on_usb():
        """DJI goggles on USB at all (ADB on or not)? macOS asks ioreg; Windows and
        Linux ask libusb (the app bundles it), which lists devices without a driver."""
        if sys.platform == "darwin":
            g = subprocess.run(["ioreg", "-p", "IOUSB", "-l", "-w", "0"],
                               capture_output=True, text=True, timeout=4)
            return "Goggles3" in (g.stdout or "")
        if "be" not in usb_be:
            be = None
            try:
                import usb.backend.libusb1 as libusb1
                dll = os.path.join(getattr(sys, "_MEIPASS", ""), "libusb-1.0.dll")
                if getattr(sys, "_MEIPASS", "") and os.path.isfile(dll):
                    be = libusb1.get_backend(find_library=lambda _n: dll)
                if be is None:
                    try:
                        import libusb_package
                        be = libusb_package.get_libusb1_backend()
                    except Exception:
                        be = None
                if be is None:
                    be = libusb1.get_backend()
            except Exception:
                be = None
            usb_be["be"] = be
        if usb_be["be"] is None:
            return False
        import usb.core
        return usb.core.find(idVendor=0x2CA3, backend=usb_be["be"]) is not None

    def _conn_poll():
        if DEMO or running["flag"]:          # a running step owns the link
            root.after(2500, _conn_poll); return

        def _apply(now):
            prev = conn_state["v"]
            if now == prev:
                return
            conn_state["v"] = now
            if now == "device":
                set_chip("adb", "ADB: connected", C_OK)
                log("✓ goggles connected", "ok")
                show_card(card(
                    "Goggles connected",
                    ["ADB root is active — the goggles are ready.",
                     "Click a feature; djAI starts by itself if needed."],
                    color=C_OK, buttons=(("OK", "dismiss"),), icon="✓"))
            elif now == "present":
                set_chip("adb", "ADB: connecting…", C_WARN)
                if prev == "device":
                    log("⚠ link dropped — reconnecting automatically…", "warn")
                else:
                    log("• goggles detected — connecting automatically…", "info")
                # Auto-connect: enable ADB by itself (no button needed). A small
                # cooldown keeps a failing attempt from hammering the USB; it then
                # retries on the next replug, or when a feature is clicked.
                if (not running["flag"]
                        and time.time() - conn_state.get("last_auto", 0) > 12):
                    conn_state["last_auto"] = time.time()
                    root.after(300, lambda: run_step("status"))
            else:  # absent
                set_chip("adb", "ADB: disconnected", C_ERR)
                if prev is not None:
                    log("⚠ goggles unplugged", "warn")
                    show_card(card(
                        "Goggles disconnected",
                        ["The goggles were unplugged / lost over USB.",
                         "Plug the USB-C cable back in — the app will notice."],
                        color=C_WARN, buttons=(("OK", "dismiss"),), icon="⚠"))

        def _check():
            try:
                r = subprocess.run(["adb", "get-state"], capture_output=True,
                                   text=True, timeout=4, env=run_env, **_NOWIN)
                adb_state = (r.stdout or "").strip()
            except Exception:
                adb_state = ""
            if adb_state == "device":
                now = "device"
                # "Computer screen" in the djAI menu on the goggles: it leaves a
                # request file; start the screen cast as if the tile was clicked.
                # Only a fresh request (< 60 s) counts, so an old one never starts
                # a cast by surprise when the app opens later. /tmp/djai-app-here
                # tells the menu this app listens; without it the menu says to open it.
                try:
                    w = subprocess.run(
                        ["adb", "shell",
                         'touch /tmp/djai-app-here; '
                         'for f in /tmp/djai-want-screen /tmp/djai-want-view; do '
                         '[ -e $f ] || continue; '
                         'age=$(( $(date +%s) - $(stat -c %Y $f) )); rm -f $f; '
                         '[ "$age" -lt 60 ] && echo "WANT $f"; done; true'],
                        capture_output=True, text=True, timeout=4, env=run_env, **_NOWIN)
                    if "djai-want-view" in (w.stdout or ""):
                        # "Share my picture › Through the cable": the goggles serve the
                        # analog picture on port 80; bring it here (8080) and open it.
                        subprocess.run(["adb", "forward", "tcp:8080", "tcp:80"],
                                       capture_output=True, timeout=4, env=run_env, **_NOWIN)

                        def _view():
                            import webbrowser
                            log("• the goggles share their picture: opening it in the browser", "info")
                            webbrowser.open("http://127.0.0.1:8080/")
                        root.after(1500, _view)
                    if "djai-want-screen" in (w.stdout or ""):
                        def _cast(tries=0):
                            if tries == 0:
                                log("• the goggles asked for this computer's screen", "info")
                            if not running["flag"]:
                                run_step("video_screen")
                                return
                            busy = running.get("step")
                            if busy == "video_screen":
                                return          # the screen goes out already
                            if tries == 0 and (busy == "video_live"
                                               or STEPS.get(busy, {}).get("stoppable")):
                                # live view etc. block the goggles' video path: end it first
                                log("• stopping the running step for the screen", "info")
                                _stop_running()
                            if tries < 20 and (busy == "video_live"
                                               or STEPS.get(busy, {}).get("stoppable")):
                                root.after(500, lambda: _cast(tries + 1))
                            else:
                                log("⚠ djAI is busy: ask for the screen again when it is done",
                                    "warn")
                        root.after(0, _cast)
                except Exception:
                    pass
            else:
                try:
                    now = "present" if _goggles_on_usb() else "absent"
                except Exception:
                    now = "absent"
            root.after(0, lambda: _apply(now))

        threading.Thread(target=_check, daemon=True).start()
        root.after(2500, _conn_poll)

    root.after(120, pump)
    bar_tick()
    root.after(1500, _conn_poll)

    def on_close():
        # Closing the app must not leave video leftovers behind: stop a running
        # step's process group, then sweep this app's own video helpers and drop
        # its adb forwards. (A fresh launch's pre_clean also sweeps, so leftovers
        # can neither linger past close nor pile up across runs.)
        proc = running.get("proc")
        if proc and proc.poll() is None:
            _kill_proc_tree(proc, hard=True)   # the running step + its children
        try:
            if sys.platform == "win32":
                # Media helpers (if any) + drop adb forwards + stop the adb server
                # this app started (it reparents, so taskkill /T above misses it).
                # Drop forwards + ask the adb server to stop gracefully first.
                for _args in (["forward", "--remove-all"], ["kill-server"]):
                    subprocess.run(["adb", *_args], timeout=6, env=run_env,
                                   stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, **_NOWIN)
                # Then force-kill this app's video helpers AND the adb server
                # daemon. `adb kill-server` can return before the adb.exe process
                # is actually gone, and that process keeps AdbWinApi.dll /
                # AdbWinUsbApi.dll loaded -- so adb.exe must really exit, or it
                # (and the DLLs) linger after the window closes.
                for _img in ("ffplay.exe", "ffmpeg.exe", "adb.exe"):
                    subprocess.run(["taskkill", "/F", "/T", "/IM", _img], timeout=5,
                                   stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, **_NOWIN)
            else:
                subprocess.run(
                    'pkill -f "g3_mirror.py"; pkill -f "ffplay -hide_banner"; '
                    'pkill -f "ep_send.py"; pkill -f "eyepiece_start.sh"; '
                    'pkill -f "ffmpeg -hide_banner -loglevel error -f avfoundation"; '
                    'adb forward --remove-all',
                    shell=True, timeout=5, env=run_env,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except Exception:
            pass
        try:
            root.destroy()
        except Exception:
            pass
        # Guarantee the process itself exits so nothing lingers in Task Manager
        # (a stray child handle or a tk after-callback can otherwise keep the
        # frozen Windows app alive after the window closes).
        if sys.platform == "win32":
            try:
                if _LOGF is not None:
                    _LOGF.flush()
            except Exception:
                pass
            os._exit(0)

    # Size the window to HOLD the page (header, tiles, log), capped at the usable
    # work area; on a shorter screen fit() makes the page give way instead of
    # scrolling. (macOS/Aqua ignores maxsize, so the geometry is set explicitly.)
    # The margin leaves room for the OS chrome: Windows has a taskbar and a title
    # bar (and DPI scaling makes its logical screen short), macOS the menu bar.
    fit_st["pending"] = True         # no fit() while the window gets its size
    root.update_idletasks()
    log_txt.config(height=LOG_LINES)  # measure the page as designed
    set_compact(False)
    root.update_idletasks()
    _margin = 112 if sys.platform == "win32" else 80
    _cap_h = max(460, _scrh - _margin)
    _need = (root.winfo_reqheight() - mid_canvas.winfo_reqheight()
             + mid.winfo_reqheight())
    # + 4 log lines of reserve where the screen has room: a long card then takes
    # them from the log, and the tiles keep their text
    _winh = min(_cap_h, _need + 2 + 4 * (_ls(f_mono) + 2))
    root.geometry(f"920x{_winh}+60+16")
    root.maxsize(3000, max(_winh, _cap_h))
    fit()

    root.protocol("WM_DELETE_WINDOW", on_close)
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
