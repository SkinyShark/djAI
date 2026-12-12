#!/usr/bin/env python3
"""djAI dependency provisioning.

The turnkey djAI app ships only itself (the GUI + a Python runtime). The helper
binaries it needs on the user's machine -- adb, ffmpeg, ffplay, libusb, toolya --
are DOWNLOADED on first use into a per-user support dir and verified by SHA-256,
instead of bloating the .dmg/.exe. The app puts that dir first on PATH, so once a
component is present everything finds it automatically.

Sources: adb comes straight from Google's official platform-tools. The others
are hosted as release assets on the project repo so we control version + hash
(ffmpeg/ffplay are static builds; toolya is the AGPL grom-labs tool, rebuilt
clean -- its corresponding source is published alongside the release).

Standalone use (also how the GUI drives it):
    python deps.py where            # print the bin dir
    python deps.py check            # list required components + present/missing
    python deps.py get [name ...]   # download missing (or the named) components
"""
from __future__ import annotations

import hashlib
import os
import platform
import shutil
import stat
import sys
import tempfile
import urllib.request
import zipfile
import tarfile
from pathlib import Path

APP_NAME = "djAI"
EXE = ".exe" if sys.platform == "win32" else ""


# ---- where downloaded components live --------------------------------------
def bin_dir() -> Path:
    if sys.platform == "darwin":
        base = Path.home() / "Library" / "Application Support" / APP_NAME
    elif sys.platform == "win32":
        base = Path(os.environ.get("LOCALAPPDATA", Path.home())) / APP_NAME
    else:
        base = Path(os.environ.get("XDG_DATA_HOME",
                                   Path.home() / ".local" / "share")) / APP_NAME
    return base / "bin"


def platform_key() -> tuple[str, str]:
    """(os, arch) with arch normalised to arm64 / x86_64."""
    m = platform.machine().lower()
    arch = "arm64" if m in ("arm64", "aarch64") else \
           "x86_64" if m in ("x86_64", "amd64") else m
    return sys.platform, arch


# ---- the manifest ----------------------------------------------------------
# Each component: the binaries it provides, the archive URL + sha256, and how to
# pull the wanted files out of the archive (member path in archive -> final name
# under bin_dir). A plain (non-archive) download uses kind "file".
# sha256 "" means "not pinned yet" -> that component can't be auto-installed
# until we fill it (so we never install an unverified binary).
_PT = "https://dl.google.com/android/repository/platform-tools_r35.0.2-{os}.zip"
_FFS = "https://github.com/eugeneware/ffmpeg-static/releases/download/b6.1.1/"

DEPS: dict = {
    ("darwin", "arm64"): {
        "adb": {
            "provides": ["adb"],
            "kind": "zip",
            "url": _PT.format(os="darwin"),
            # platform-tools r35.0.2 (darwin, universal adb). Pinned from Google.
            "sha256": "1820078db90bf21628d257ff052528af1c61bb48f754b3555648f5652fa35d78",
            "members": {"platform-tools/adb": "adb"},
        },
        # ffmpeg: static build (libx264 + avfoundation, system libs only) from the
        # ffmpeg-static project's versioned GitHub release. Pinned by SHA-256; we
        # do not redistribute it -- the app fetches it from that release.
        "ffmpeg":  {"provides": ["ffmpeg"],  "kind": "file", "as": "ffmpeg",
                    "url": _FFS + "ffmpeg-darwin-arm64",
                    "sha256": "a90e3db6a3fd35f6074b013f948b1aa45b31c6375489d39e572bea3f18336584"},
        # Hosted as release assets (filled when uploaded):
        "ffplay":  {"provides": ["ffplay"],  "kind": "zip", "url": "", "sha256": "",
                    "members": {"ffplay": "ffplay"}},
        "libusb":  {"provides": ["libusb-1.0.0.dylib"], "kind": "file",
                    "url": "", "sha256": "", "as": "lib/libusb-1.0.0.dylib"},
        "toolya":  {"provides": ["toolya"], "kind": "file", "url": "", "sha256": "",
                    "as": "toolya"},
    },
}
# x86_64 macOS mirrors arm64 but with its own URLs/hashes (filled later).
DEPS[("darwin", "x86_64")] = {k: dict(v) for k, v in DEPS[("darwin", "arm64")].items()}
DEPS[("darwin", "x86_64")]["adb"] = dict(DEPS[("darwin", "arm64")]["adb"])
DEPS[("darwin", "x86_64")]["ffmpeg"] = {
    "provides": ["ffmpeg"], "kind": "file", "as": "ffmpeg",
    "url": _FFS + "ffmpeg-darwin-x64",
    "sha256": "ebdddc936f61e14049a2d4b549a412b8a40deeff6540e58a9f2a2da9e6b18894"}

# ---- Windows (x86_64) ------------------------------------------------------
# adb.exe needs AdbWinApi.dll + AdbWinUsbApi.dll beside it, so we extract all
# three. r35.0.0 is the newest platform-tools that Google still archives for
# Windows under a pinnable versioned URL (…_r35.0.2-windows.zip is 404).
_PTW = "https://dl.google.com/android/repository/platform-tools_r35.0.0-windows.zip"
DEPS[("win32", "x86_64")] = {
    "adb": {
        "provides": ["adb"],
        "kind": "zip",
        "url": _PTW,
        "sha256": "7ab78a8f8b305ae4d0de647d99c43599744de61a0838d3a47bda0cdffefee87e",
        "members": {
            "platform-tools/adb.exe": "adb.exe",
            "platform-tools/AdbWinApi.dll": "AdbWinApi.dll",
            "platform-tools/AdbWinUsbApi.dll": "AdbWinUsbApi.dll",
        },
    },
    # ffmpeg: same pinned ffmpeg-static release as macOS (plain .exe download).
    "ffmpeg":  {"provides": ["ffmpeg"], "kind": "file", "as": "ffmpeg.exe",
                "url": _FFS + "ffmpeg-win32-x64",
                "sha256": "04e1307997530f9cf2fe35cba2ca7e8875ca91da02f89d6c7243df819c94ad00"},
    # Hosted as release assets (filled when uploaded), like macOS:
    "ffplay":  {"provides": ["ffplay"], "kind": "zip", "url": "", "sha256": "",
                "members": {"ffplay.exe": "ffplay.exe"}},
    # libusb-1.0.dll is bundled into the build by the spec (like the dylib on
    # macOS); kept here as a hosted slot in case a runtime download is wanted.
    "libusb":  {"provides": ["libusb-1.0.dll"], "kind": "file", "url": "",
                "sha256": "", "as": "libusb-1.0.dll"},
    # toolya is a Unix-only host helper (SELinux-permissive fallback); unused on
    # Windows, so there is no toolya slot here.
}

# Which components the app needs to be fully functional. ffplay is NOT here: the
# live viewer (tools/g3_mirror.py) falls back to a browser window without it, and
# a static ffplay is awkward (needs SDL). libusb ships inside the app bundle with
# pyusb, so it isn't a required download either -- both stay optional manifest
# slots that can be hosted later.
REQUIRED = ["adb", "ffmpeg", "toolya"]


def _catalog() -> dict:
    return DEPS.get(platform_key(), {})


# ---- presence --------------------------------------------------------------
def _search_paths() -> list[Path]:
    dirs = [bin_dir()]
    env = os.environ.get("PATH", "")
    dirs += [Path(p) for p in env.split(os.pathsep) if p]
    return dirs


def have(binary: str) -> str:
    """Return the full path to `binary` if present (support bin dir or PATH)."""
    name = binary if binary.endswith((".dylib", ".so", ".dll")) else binary + EXE
    for d in _search_paths():
        p = d / name
        if p.exists():
            return str(p)
    return shutil.which(binary) or ""


def status() -> dict:
    """{component: {'provides': [...], 'present': bool, 'installable': bool}}."""
    out = {}
    cat = _catalog()
    for name, spec in cat.items():
        present = all(have(b) for b in spec["provides"])
        out[name] = {
            "provides": spec["provides"],
            "present": present,
            "installable": bool(spec.get("url") and spec.get("sha256")),
        }
    return out


def missing(required: list[str] | None = None) -> list[str]:
    req = required if required is not None else REQUIRED
    st = status()
    return [n for n in req if n in st and not st[n]["present"]]


# ---- lookups by provided binary (what the GUI's `needs` lists use) ---------
def provider_of(binary: str) -> str:
    """Name of the catalog component that provides `binary` (e.g. 'ffmpeg'->'ffmpeg',
    'ffplay'->'ffplay'); '' if none on this platform."""
    for name, spec in _catalog().items():
        if binary in spec["provides"]:
            return name
    return ""


def can_install(binary: str) -> bool:
    """True if we can auto-download a component that provides `binary`."""
    name = provider_of(binary)
    if not name:
        return False
    spec = _catalog()[name]
    return bool(spec.get("url") and spec.get("sha256"))


def install_for(binary: str, log=print) -> bool:
    """Download+install the component that provides `binary`."""
    name = provider_of(binary)
    return install_one(name, log) if name else False


# ---- download + verify + extract -------------------------------------------
def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _ssl_context():
    """A verifying SSL context. The framework/bundled Python doesn't use the
    macOS keychain, so fall back to certifi's CA bundle (shipped in the app).
    Verification is never disabled -- we check the SHA-256 afterwards regardless."""
    import ssl
    try:
        import certifi
        return ssl.create_default_context(cafile=certifi.where())
    except Exception:
        return ssl.create_default_context()


def _download(url: str, dst: Path, log=print) -> None:
    log(f"[deps] downloading {url}")
    req = urllib.request.Request(url, headers={"User-Agent": "djAI-installer"})
    with urllib.request.urlopen(req, timeout=120, context=_ssl_context()) as r, \
            open(dst, "wb") as f:
        shutil.copyfileobj(r, f)


def _place(src: Path, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dst)
    if not dst.name.endswith((".dylib", ".so", ".dll")):
        dst.chmod(dst.stat().st_mode | stat.S_IEXEC | stat.S_IXGRP | stat.S_IXOTH)


def install_one(name: str, log=print) -> bool:
    spec = _catalog().get(name)
    if not spec:
        log(f"[deps] unknown component: {name}"); return False
    url, want = spec.get("url"), spec.get("sha256")
    if not url or not want:
        log(f"[deps] {name}: no pinned source yet (url/sha256 missing)"); return False
    out = bin_dir()
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td) / "download"
        _download(url, tmp, log)
        got = _sha256(tmp)
        if got != want:
            log(f"[deps] {name}: SHA-256 MISMATCH\n  expected {want}\n  got      {got}")
            return False
        kind = spec.get("kind", "file")
        if kind == "zip":
            with zipfile.ZipFile(tmp) as z:
                for member, target in spec["members"].items():
                    z.extract(member, td)
                    _place(Path(td) / member, out / target)
        elif kind in ("tar", "tgz", "tar.gz"):
            with tarfile.open(tmp) as t:
                for member, target in spec["members"].items():
                    t.extract(member, td)  # noqa: S202 (members are from our manifest)
                    _place(Path(td) / member, out / target)
        else:  # plain file
            _place(tmp, out / spec.get("as", name + EXE))
    log(f"[deps] {name}: installed into {out}")
    return True


def install_missing(required: list[str] | None = None, log=print) -> list[str]:
    """Install every missing+installable required component. Returns still-missing."""
    for name in list(missing(required)):
        st = status().get(name, {})
        if st.get("installable"):
            install_one(name, log)
    return missing(required)


# ---- CLI -------------------------------------------------------------------
def _main(argv: list[str]) -> int:
    cmd = argv[0] if argv else "check"
    if cmd == "where":
        print(bin_dir()); return 0
    if cmd == "check":
        print(f"platform: {platform_key()}   bin: {bin_dir()}")
        for name, s in status().items():
            mark = "ok " if s["present"] else ("get" if s["installable"] else "n/a")
            print(f"  [{mark}] {name:8s} -> {', '.join(s['provides'])}")
        miss = missing()
        print("missing (required):", ", ".join(miss) if miss else "none")
        return 0
    if cmd == "get":
        names = argv[1:] or None
        still = (install_missing(None) if names is None
                 else [n for n in names if not install_one(n)])
        if still:
            print("still missing:", ", ".join(still)); return 1
        print("all requested components present"); return 0
    print(__doc__); return 2


if __name__ == "__main__":
    raise SystemExit(_main(sys.argv[1:]))
