#!/usr/bin/env python3
"""The djAI app's host steps in Python: connect, readiness check, getting the
recordings and the guided start.

The app writes these steps as /bin/sh strings (CONNECT_TRIES, SELF_HEAL_CONNECT,
ENSURE_READY, the recordings download, the guided start). Windows has no /bin/sh,
perl or pkill, so there the app runs this file instead. It does the same and
prints the same markers ([djai-connected], [djai-need-activate], [ok], ...),
which the app reads to pick its next card.

Usage:  host_steps.py connect | ready | pull DIR [avi|mp4] | guided | after-replug
Env:    ADB          adb command (default "adb")
        ODJI_TOOLYA  path to toolya (guided start: SELinux Permissive)
"""
import os
import shlex
import subprocess
import sys
import threading
import time
from datetime import date
from pathlib import Path

# In the bundled app everything sits under _MEIPASS, in a checkout around this file.
REPO = Path(getattr(sys, "_MEIPASS", Path(__file__).resolve().parent.parent))
INSTALLER_PY = REPO / "installer" / "installer.py"
ANALOG_DEPLOY = REPO / "installer" / "analog_deploy.py"

# Where the goggles record (s2_sdr_daemon's DVR folders). Older recordings are moved
# in here by the RAM deploy and the boot script, so these two are all there is.
CLIP_DIRS = ("/mnt/media_rw/sdcard0/DCIM/djAI", "/sdcard/DCIM/djAI")

# No console window flashing up on Windows for every adb call.
_NOWIN = {"creationflags": 0x08000000} if sys.platform == "win32" else {}


def log(msg=""):
    print(msg, flush=True)


def _adb_argv():
    raw = os.environ.get("ADB", "adb").strip() or "adb"
    return shlex.split(raw, posix=(sys.platform != "win32")) or ["adb"]


ADB = _adb_argv()


def py_argv(script, *args):
    """Run another of the app's Python scripts: the bundled app runs it with
    itself (--run-py), a checkout with this Python."""
    exe = sys.executable or "python3"
    if getattr(sys, "frozen", False):
        return [exe, "--run-py", str(script), *args]
    return [exe, str(script), *args]


def adb_q(*args, timeout=20):
    """adb without showing anything: (returncode, stdout). Its stderr stays out of
    the log on purpose: "no devices" / "offline" there would read as an error."""
    try:
        p = subprocess.run(ADB + list(args), stdout=subprocess.PIPE,
                           stderr=subprocess.DEVNULL, text=True, errors="replace",
                           timeout=timeout, **_NOWIN)
        return p.returncode, p.stdout or ""
    except (OSError, subprocess.TimeoutExpired):
        return 1, ""


def adb_state():
    return adb_q("get-state", timeout=8)[1].strip()


def run_shown(argv, timeout=None, env=None):
    """Run a command, pass its output through, return its exit code. With a
    timeout it is stopped then, like the shell steps' `perl -e 'alarm N'`."""
    try:
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True, errors="replace", bufsize=1, env=env,
                             **_NOWIN)
    except OSError as e:
        log("[!] could not start %s: %s" % (Path(argv[0]).name, e))
        return 127

    def pump():
        for ln in p.stdout:
            sys.stdout.write(ln)
            sys.stdout.flush()

    t = threading.Thread(target=pump, daemon=True)
    t.start()
    try:
        rc = p.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
        rc = 142                      # what the shell reports for a process alarm() ended
    t.join(3)
    return rc


def selinux_mode():
    """Permissive / Enforcing. getenforce on these goggles now and then answers
    "Permission denied", so ask a few times and fall back to sysfs."""
    seen = ""
    for _ in range(3):
        seen = adb_q("shell", "getenforce 2>/dev/null || cat /sys/fs/selinux/enforce "
                     "2>/dev/null")[1].replace("\r", "").strip()
        if seen in ("Permissive", "0"):
            return "Permissive"
        if seen in ("Enforcing", "1"):
            return "Enforcing"
        time.sleep(0.4)
    return seen or "unknown"


# ---------------------------------------------------------------------------
# connect: switch ADB on over DUML (CONNECT_TRIES / SELF_HEAL_CONNECT)
# ---------------------------------------------------------------------------
def connect_tries():
    """Up to 2 short tries with an adb server reset between them, so a handshake
    that does not go through the first time is simply tried again."""
    for t in (1, 2):
        if adb_state() == "device":
            return
        log("[i] connecting over DUML (try %d/2)..." % t)
        adb_q("kill-server")
        # short: just long enough to send the DUML sequence
        run_shown(py_argv(INSTALLER_PY, "--status", "--yes"), timeout=6)
        # The goggles come back as ADB but "offline" at first: bring them online
        # (no replug needed) as soon as they show up.
        for _ in range(5):
            if adb_state() == "device":
                break
            devs = adb_q("devices")[1].split()
            if "offline" in devs:
                adb_q("reconnect", "offline")
            time.sleep(1)
        if adb_state() == "device":
            return
        adb_q("kill-server")


def do_connect():
    connect_tries()
    if adb_state() == "device":
        log("[djai-connected]")
        return 0
    log("[djai-connect-failed] DUML handshake did not go through after 3 tries.")
    return 7


def do_ready():
    """Before a video feature: connected, and djAI active (SELinux Permissive)?
    Not active -> [djai-need-activate]: the app then runs the guided start."""
    connect_tries()
    if adb_q("get-state", timeout=8)[0] != 0:
        log("[djai-connect-failed] Goggles not reachable over ADB after 3 tries.")
        return 7
    mode = selinux_mode()
    if mode != "Permissive":
        log("[djai-need-activate] goggles are stock (SELinux=%s) - djAI not active yet."
            % mode)
        return 7
    log("[i] djAI active (permissive) - continuing.")
    return 0


# ---------------------------------------------------------------------------
# pull: the recordings as djAI_*.avi (as recorded) or djAI_*.mp4 (H.264)
# ---------------------------------------------------------------------------
def do_pull(pick, fmt):
    fmt = fmt if fmt in ("avi", "mp4") else "avi"
    dst = Path(pick) / ("djAI_" + date.today().isoformat())
    dst.mkdir(parents=True, exist_ok=True)
    log("[i] Target folder: %s  (format: %s)" % (dst, fmt))
    got, done = 0, set()
    for src in CLIP_DIRS:
        names = adb_q("shell", "ls %s 2>/dev/null" % src)[1].replace("\r", "").split()
        for name in names:
            # one card can show under both paths: each clip once
            if not name.endswith(".avi") or name in done:
                continue
            done.add(name)
            base = name[:-4]
            if fmt == "mp4":
                # pull to a hidden .avi next to it, then make the .mp4 from it
                tmp = dst / (".%s.src.avi" % base)
                ok = adb_q("pull", "%s/%s" % (src, name), str(tmp), timeout=1800)[0] == 0
                if ok:
                    try:
                        ok = subprocess.run(
                            ["ffmpeg", "-nostdin", "-loglevel", "error", "-y", "-i",
                             str(tmp), "-c:v", "libx264", "-preset", "veryfast",
                             "-pix_fmt", "yuv420p", "-crf", "20",
                             str(dst / (base + ".mp4"))],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                            **_NOWIN).returncode == 0
                    except OSError:
                        ok = False
                    if ok:
                        got += 1
                        log("[i]   %s -> %s.mp4" % (name, base))
                    else:
                        log("[!]   %s: conversion failed" % name)
                try:
                    tmp.unlink()
                except OSError:
                    pass
            elif adb_q("pull", "%s/%s" % (src, name), str(dst / name),
                       timeout=1800)[0] == 0:
                got += 1
                log("[i]   %s -> %s" % (name, name))
    n = len(list(dst.glob("*." + fmt)))
    if got:
        log("[ok] %d clips as djAI_*.%s in %s" % (n, fmt, dst))
    else:
        log("[i] no recordings found on the goggles")
    return 0


# ---------------------------------------------------------------------------
# guided start: ADB on, SELinux Permissive, djAI into RAM (or ask for the replug)
# ---------------------------------------------------------------------------
def start_djai():
    """The RAM deploy, without setting Permissive again: that is done already,
    and another toolya run could make the USB stick once more."""
    env = dict(os.environ)
    env.pop("ODJI_TOOLYA", None)
    return run_shown(py_argv(ANALOG_DEPLOY, "start"), env=env)


def do_guided():
    rc = run_shown(py_argv(INSTALLER_PY, "--status", "--yes"), timeout=130)
    if rc != 0:
        return rc
    if selinux_mode() == "Permissive":
        log("[i] SELinux is already permissive - no toolya needed.")
    else:
        toolya = os.environ.get("ODJI_TOOLYA", "").strip()
        if not toolya:
            log("[!] toolya not found: cannot set SELinux Permissive.")
            return 1
        adb_q("kill-server")
        run_shown([toolya, "selinux", "permissive", "--yes"])
        adb_q("start-server")
        time.sleep(2)
    # If ADB survived permissive, start djAI right away: no replug, no second DUML
    # handshake. Only if ADB really dropped ask for the one replug (-> after-replug).
    adb_q("reconnect")
    time.sleep(1)
    if adb_state() != "device":
        log("[need-replug] ADB dropped after permissive - one USB replug needed.")
        return 0
    log("[i] ADB still up after permissive - starting djAI directly (no replug needed).")
    rc = start_djai()
    if rc == 0:
        log("[djai-active-now]")
    return rc


def do_after_replug():
    rc = run_shown(py_argv(INSTALLER_PY, "--status", "--yes"), timeout=130)
    if rc != 0:
        return rc
    return start_djai()


def main(argv):
    cmd = argv[1] if len(argv) > 1 else ""
    if cmd == "connect":
        return do_connect()
    if cmd == "ready":
        return do_ready()
    if cmd == "pull" and len(argv) > 2:
        return do_pull(argv[2], argv[3] if len(argv) > 3 else "avi")
    if cmd == "guided":
        return do_guided()
    if cmd == "after-replug":
        return do_after_replug()
    log(__doc__.split("\n\n")[-1].strip())
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
