# -*- mode: python ; coding: utf-8 -*-
"""PyInstaller spec for the djAI turnkey app (macOS, arm64).

Builds a self-contained djAI.app: its own Python + tkinter + PIL + pyusb/libusb
+ certifi, plus the PC-side scripts (tools/) and the GUI assets. The on-goggles
code (installer.py, sdr/) is NOT bundled -- the app downloads it from main at
install time (STAGE_FROM_MAIN). Helper binaries (adb/ffmpeg/toolya) are
downloaded + SHA-256-verified on first use (installer/deps.py).

Build:  pyinstaller --clean --noconfirm installer/djai.spec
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
# On-goggles code: auto_connect runs installer.py + sdr/ from the app directly,
# and STAGE_FROM_MAIN falls back to these when GitHub is unreachable. duml is
# already under tools/. installer.py reaches tools/duml via REPO/tools.
datas += [(str(REPO / "installer" / "installer.py"), "installer")]
# analog_deploy.py is launched as a --run-py subprocess (not imported), so bundle
# it explicitly -- the cross-platform RAM deploy used by "Test analog"/"Stop".
datas += [(str(REPO / "installer" / "analog_deploy.py"), "installer")]
datas += collect("installer/payload", "installer/payload")
datas += collect("sdr", "sdr")
# UI mods: compiled mods/build/*.so (gitignored) + themes/wallpapers. Shipped so
# the overlay can supply the .so the GitHub tarball lacks, and so a test build
# (DJAI_REPO_ONLY) can deploy everything straight from the app.
datas += collect("mods", "mods")
# AGPL: the app ships the toolya binary, so it must carry toolya's LICENSE/NOTICE
# and a pointer to its published corresponding source (SkinyShark/toolya).
datas += collect("installer/licenses", "installer/licenses")

# libusb backend dylib (resolve the Homebrew symlink to the real file).
_libusb = os.path.realpath("/opt/homebrew/lib/libusb-1.0.0.dylib")
binaries = [(_libusb, ".")] if os.path.exists(_libusb) else []

# TEST-ONLY: bundle toolya for a clean-machine end-to-end test (set
# DJAI_BUNDLE_TOOLYA=1). NEVER set this for a distributed build -- toolya is
# AGPL-3.0 and must be hosted with its published source instead (HOSTING.md).
_toolya = str(REPO / "tools" / "bin" / "toolya")
if os.environ.get("DJAI_BUNDLE_TOOLYA") == "1" and os.path.exists(_toolya):
    binaries.append((_toolya, "tools/bin"))  # _MEIPASS/tools/bin/toolya (resolve_toolya)
    print("djai.spec: TEST build -- bundling toolya (do NOT distribute)")

# TEST-ONLY (separate from toolya): write the .use_bundle marker so the app runs
# the bundled goggles code directly instead of downloading it from main. Set
# DJAI_BUNDLE_CODE=1 to exercise local (unpushed) goggles changes. LEAVE UNSET to
# test the real production path, where the app fetches the goggles code from main.
if os.environ.get("DJAI_BUNDLE_CODE") == "1":
    print("djai.spec: TEST build -- .use_bundle marker (run goggles code from bundle)")
    import tempfile as _tf
    _mk = os.path.join(_tf.mkdtemp(), ".use_bundle")
    open(_mk, "w").write("test build: run goggles code from the bundle\n")
    datas.append((_mk, "installer"))         # -> _MEIPASS/installer/.use_bundle

# TEST builds can bake installer/.stage_branch so the app fetches the goggles
# code from that branch (e.g. develop) instead of main. Production (main) builds
# leave DJAI_STAGE_BRANCH unset -> no marker -> main. (Distinct from
# .use_bundle, which runs the bundled code offline; this still fetches, from the
# named branch.)
_stage_branch = os.environ.get("DJAI_STAGE_BRANCH", "").strip()
if _stage_branch:
    import tempfile as _tf2
    _sbm = os.path.join(_tf2.mkdtemp(), ".stage_branch")
    open(_sbm, "w").write(_stage_branch + "\n")
    datas.append((_sbm, "installer"))        # -> _MEIPASS/installer/.stage_branch
    print("djai.spec: stage branch =", _stage_branch)

a = Analysis(
    ["djai_app.py"],
    pathex=[str(SPEC_DIR)],          # find djai_installer, deps
    binaries=binaries,
    datas=datas,
    hiddenimports=[
        "usb.backend.libusb1", "usb.backend.libusb0", "usb.backend.openusb",
        "PIL._tkinter_finder", "PIL.Image", "PIL.ImageTk", "PIL.ImageDraw",
        "PIL.ImageFont", "certifi",
        # Modules the --run-py scripts (installer.py / g3_mirror.py / ep_send.py /
        # duml) import but the GUI itself doesn't -- they run as data, so their
        # imports aren't analysed. Without these: ModuleNotFoundError at runtime.
        "json", "argparse", "binascii", "collections", "ctypes", "dataclasses",
        "datetime", "hashlib", "importlib", "importlib.util", "io", "platform",
        "re", "select", "signal", "socket", "struct", "termios", "tty", "webbrowser",
        "http", "http.server", "urllib", "urllib.request", "urllib.parse",
        "urllib.error", "fcntl", "pty", "array", "ipaddress", "secrets",
    ],
    hookspath=[], runtime_hooks=[], excludes=["numpy", "pytest"],
    noarchive=False,
)
pyz = PYZ(a.pure)

exe = EXE(
    pyz, a.scripts, [], exclude_binaries=True,
    name="djAI", console=False, target_arch="arm64",
    codesign_identity=None, entitlements_file=None,
)
coll = COLLECT(exe, a.binaries, a.datas, name="djAI")

app = BUNDLE(
    coll,
    name="djAI.app",
    icon=str(REPO / "installer" / "assets" / "djai.icns"),
    bundle_identifier="net.skinyshark.djai",
    info_plist={
        "CFBundleName": "djAI",
        "CFBundleDisplayName": "djAI",
        "CFBundleShortVersionString": "0.1.0",
        "NSHighResolutionCapable": True,
        "LSMinimumSystemVersion": "11.0",
        # The app asks for Screen Recording at runtime (screen cast to goggles).
        "NSCameraUsageDescription": "djAI mirrors your screen to the goggles.",
    },
)
