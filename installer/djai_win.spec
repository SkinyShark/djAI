# -*- mode: python ; coding: utf-8 -*-
"""PyInstaller spec for the djAI turnkey app (Windows, x86_64).

Windows sibling of djai.spec. Builds a self-contained onedir app
(dist/djAI/djAI.exe) with its own Python + tkinter + PIL + pyusb + certifi,
the PC-side scripts (tools/), the GUI assets, and libusb-1.0.dll for the DUML
USB path. Helper binaries (adb.exe + DLLs, toolya.exe) are fetched/built in CI
into tools/bin and bundled here, ffmpeg.exe included (video features).

Build (on Windows):  pyinstaller --clean --noconfirm installer/djai_win.spec
"""
import os
from pathlib import Path

SPEC_DIR = Path(SPECPATH).resolve()          # installer/
REPO = SPEC_DIR.parent


def collect(src_rel, dest_prefix):
    """(file, dest-dir) tuples for every file under REPO/src_rel, skipping
    binaries/caches we don't want in the app."""
    out, base = [], REPO / src_rel
    for root, dirs, files in os.walk(base):
        dirs[:] = [d for d in dirs
                   if d not in ("__pycache__", "bin", ".git")]
        for f in files:
            if f.endswith((".pyc", ".pyo")) or f == ".DS_Store":
                continue
            full = Path(root) / f
            rel = full.relative_to(base)
            dest = str((Path(dest_prefix) / rel).parent)
            out.append((str(full), dest))
    return out


datas = collect("tools", "tools") + collect("installer/assets", "installer/assets")
# On-goggles code: auto_connect runs installer.py from the app directly, and
# STAGE_FROM_MAIN falls back to these when GitHub is unreachable.
datas += [(str(REPO / "installer" / "installer.py"), "installer")]
# analog_deploy.py is launched as a --run-py subprocess (not imported), so it is
# not pulled in by import analysis -- bundle it explicitly for the RAM deploy.
datas += [(str(REPO / "installer" / "analog_deploy.py"), "installer")]
# host_steps.py: the connect / ready / recordings / guided-start steps on Windows
# (also run as --run-py subprocesses, so bundle it explicitly as well).
datas += [(str(REPO / "installer" / "host_steps.py"), "installer")]
datas += collect("installer/payload", "installer/payload")
datas += collect("sdr", "sdr")
datas += collect("mods", "mods")
# AGPL: if a toolya binary is ever shipped, its LICENSE/NOTICE must ride along.
datas += collect("installer/licenses", "installer/licenses")
# toolya.exe is built in CI under tools/bin (which collect() skips); bundle it
# explicitly so the app can set SELinux Permissive on Windows. resolve_toolya()
# finds it at _MEIPASS/tools/bin/toolya.exe.
_toolya_exe = REPO / "tools" / "bin" / "toolya.exe"
if _toolya_exe.exists():
    datas += [(str(_toolya_exe), "tools/bin")]
# adb.exe (+ its two DLLs) is fetched in CI into tools/bin (collect() skips bin/).
# Bundle it explicitly so adb ships inside the app: on Windows there is no
# Homebrew fallback, so a bundled adb is what makes "find the goggles" work out
# of the box. djai_installer puts tools/bin on PATH at startup.
for _abn in ("adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll"):
    _abp = REPO / "tools" / "bin" / _abn
    if _abp.exists():
        datas += [(str(_abp), "tools/bin")]

# ffmpeg.exe is fetched in CI into tools/bin (collect() skips bin/). Bundle it so
# the video features (recordings transcode, screen->goggles capture) work without
# a first-use download, just like adb. deps.have("ffmpeg") then finds it on PATH.
_ffmpeg_exe = REPO / "tools" / "bin" / "ffmpeg.exe"
if _ffmpeg_exe.exists():
    datas += [(str(_ffmpeg_exe), "tools/bin")]

# TEST builds can bake installer/.stage_branch so the app pulls the goggles code
# from that branch (e.g. develop) instead of main -- for a private test .exe.
# Production (main) builds leave DJAI_STAGE_BRANCH unset -> no marker -> main.
_stage_branch = os.environ.get("DJAI_STAGE_BRANCH", "").strip()
if _stage_branch:
    import tempfile as _tf
    _sbm = os.path.join(_tf.mkdtemp(), ".stage_branch")
    open(_sbm, "w").write(_stage_branch + "\n")
    datas.append((_sbm, "installer"))       # -> _MEIPASS/installer/.stage_branch
    print("djai_win.spec: stage branch =", _stage_branch)

# ---- libusb-1.0.dll (DUML USB backend for pyusb) ---------------------------
# Best-effort: prefer an explicit path (CI sets DJAI_LIBUSB_DLL), else the
# libusb-package wheel's bundled dll. The build still succeeds without it; the
# USB-enable step just can't run until the dll is present.
binaries = []
_dll = os.environ.get("DJAI_LIBUSB_DLL", "")
if _dll and os.path.exists(_dll):
    binaries.append((_dll, "."))
else:
    try:
        import libusb_package
        for _p in Path(libusb_package.__file__).parent.rglob("libusb-1.0.dll"):
            binaries.append((str(_p), "."))
            break
    except Exception:
        pass

a = Analysis(
    ["djai_app.py"],
    pathex=[str(SPEC_DIR)],          # find djai_installer, deps
    binaries=binaries,
    datas=datas,
    hiddenimports=[
        "usb.backend.libusb1", "usb.backend.libusb0", "usb.backend.openusb",
        "PIL._tkinter_finder", "PIL.Image", "PIL.ImageTk", "PIL.ImageDraw",
        "PIL.ImageFont", "certifi",
        # Modules the --run-py scripts import but the GUI itself doesn't (they
        # run as data, so their imports aren't analysed). Unix-only modules
        # (termios/tty/fcntl/pty) are omitted: the scripts guard them behind
        # platform.system() != "Windows" and never import them here.
        "json", "argparse", "binascii", "collections", "ctypes",
        "ctypes.wintypes", "dataclasses", "datetime", "hashlib", "importlib",
        "importlib.util", "io", "platform", "re", "select", "signal", "socket",
        "struct", "webbrowser", "http", "http.server", "urllib",
        "urllib.request", "urllib.parse", "urllib.error", "array", "ipaddress",
        "secrets", "winreg",
    ],
    hookspath=[], runtime_hooks=[], excludes=["numpy", "pytest"],
    noarchive=False,
)
pyz = PYZ(a.pure)

exe = EXE(
    pyz, a.scripts, [], exclude_binaries=True,
    name="djAI", console=False,
    icon=str(REPO / "installer" / "assets" / "djai.ico"),
)
coll = COLLECT(exe, a.binaries, a.datas, name="djAI")
