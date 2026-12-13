#!/usr/bin/env python3
"""background.py — prepare and install ODJI home/screensaver pictures.

The mod_background mod redirects the stock N3 image paths to files under
/data/local/tmp/odji/bg (see mods/mods/background/README.md). This helper
turns any picture into the two sizes the UI wants and pushes them:

    <name>.jpg        1920x1080  home screen
    idle-<name>.jpg   2304x1080  anti-burn-in slideshow (mirrored side strips)

Examples:
    python3 mods/host/background.py --install ~/Pictures/aurora.jpg
    python3 mods/host/background.py --apply aurora
    python3 mods/host/background.py --list
    python3 mods/host/background.py --stock

Only /data/local/tmp is written; /system and /vendor are untouched. The home
picture is read once at UI start, the screensaver as it cycles, so --apply is
enough for the saver and a UI restart is needed for the home screen.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile

BG_DIR = "/data/local/tmp/odji/bg"
BG_CONF = "/data/local/tmp/odji/bg.conf"
HOME_SIZE = (1920, 1080)
IDLE_SIZE = (2304, 1080)


def adb(args: list[str], serial: str | None = None, check: bool = True):
    cmd = ["adb"] + (["-s", serial] if serial else []) + args
    r = subprocess.run(cmd, capture_output=True, text=True)
    if check and r.returncode != 0:
        raise RuntimeError((r.stdout + r.stderr).strip() or "adb failed")
    return r.returncode, (r.stdout + r.stderr).strip()


def shell(cmd: str, serial: str | None = None, check: bool = True):
    return adb(["shell", cmd], serial=serial, check=check)


def slug(name: str) -> str:
    s = re.sub(r"[^a-z0-9_-]+", "-", name.lower()).strip("-")
    return s or "custom"


def _load_pillow():
    try:
        from PIL import Image, ImageOps  # noqa: F401
    except ImportError as exc:  # pragma: no cover - host dependent
        raise SystemExit(
            "Pillow is required for --install (pip install pillow)") from exc
    return Image, ImageOps


def prepare(src: str, home_path: str, idle_path: str) -> None:
    """Write the 1920x1080 home and 2304x1080 idle JPEGs."""
    Image, ImageOps = _load_pillow()
    with Image.open(src) as raw:
        im = ImageOps.exif_transpose(raw).convert("RGB")
    home = ImageOps.fit(im, HOME_SIZE, Image.LANCZOS)

    side = (IDLE_SIZE[0] - HOME_SIZE[0]) // 2
    idle = Image.new("RGB", IDLE_SIZE)
    idle.paste(home, (side, 0))
    left = home.crop((0, 0, side, HOME_SIZE[1])).transpose(Image.FLIP_LEFT_RIGHT)
    right = home.crop((HOME_SIZE[0] - side, 0, HOME_SIZE[0], HOME_SIZE[1])) \
        .transpose(Image.FLIP_LEFT_RIGHT)
    idle.paste(left, (0, 0))
    idle.paste(right, (side + HOME_SIZE[0], 0))

    home.save(home_path, "JPEG", quality=92, optimize=True, subsampling=0)
    idle.save(idle_path, "JPEG", quality=92, optimize=True, subsampling=0)
    # the djAI menu lays the home picture over the whole screen; it needs it raw
    with Image.open(home_path) as saved, open(os.path.splitext(home_path)[0] + ".rgb", "wb") as f:
        f.write(saved.convert("RGB").tobytes())


def install(src: str, name: str | None, serial: str | None, apply: bool) -> int:
    if not os.path.exists(src):
        raise SystemExit("no such file: " + src)
    name = slug(name or os.path.splitext(os.path.basename(src))[0])
    shell(f"mkdir -p {BG_DIR}", serial=serial)
    with tempfile.TemporaryDirectory(prefix="odji-bg-") as tmp:
        home = os.path.join(tmp, f"{name}.jpg")
        idle = os.path.join(tmp, f"idle-{name}.jpg")
        prepare(src, home, idle)
        adb(["push", home, f"{BG_DIR}/{name}.jpg"], serial=serial)
        adb(["push", idle, f"{BG_DIR}/idle-{name}.jpg"], serial=serial)
        adb(["push", os.path.join(tmp, f"{name}.rgb"), f"{BG_DIR}/{name}.rgb"], serial=serial)
    shell(f"chmod 644 {BG_DIR}/{name}.jpg {BG_DIR}/idle-{name}.jpg {BG_DIR}/{name}.rgb",
          serial=serial)
    print(f"installed {name}.jpg and idle-{name}.jpg in {BG_DIR}")
    if apply:
        return apply_choice(name, serial)
    print(f"select it with: --apply {name}")
    return 0


def _write_conf(lines: list[str], serial: str | None) -> int:
    quoted = " ".join("'" + line.replace("'", "") + "'" for line in lines)
    shell(f"printf '%s\\n' {quoted} > {BG_CONF}.tmp && mv {BG_CONF}.tmp {BG_CONF}",
          serial=serial)
    print("bg.conf:")
    for line in lines:
        print("  " + line)
    return 0


def apply_choice(name: str, serial: str | None) -> int:
    name = slug(name)
    rc, listing = shell(f"ls {BG_DIR} 2>/dev/null", serial=serial, check=False)
    files = listing.split()
    home = f"{name}.jpg"
    idle = f"idle-{name}.jpg"
    if home not in files:
        raise SystemExit(f"{home} is not installed (see --list)")
    if idle not in files:
        idle = home  # a home-only install still works as the saver picture
    rc = _write_conf([f"home={BG_DIR}/{home}", f"idle={BG_DIR}/{idle}"],
                     serial)
    print("screensaver: applies on its next cycle; home: restart the UI.")
    return rc


def stock(serial: str | None) -> int:
    rc = _write_conf(["home=stock", "idle=stock"], serial)
    print("stock pictures restored (restart the UI for the home screen).")
    return rc


def remove(name: str, serial: str | None) -> int:
    name = slug(name)
    shell(f"rm -f {BG_DIR}/{name}.jpg {BG_DIR}/idle-{name}.jpg {BG_DIR}/{name}.rgb",
          serial=serial, check=False)
    print(f"removed {name}")
    return 0


def list_images(serial: str | None) -> int:
    rc, out = shell(
        f"ls -l {BG_DIR} 2>/dev/null; echo ---; cat {BG_CONF} 2>/dev/null",
        serial=serial, check=False)
    print(out or "(nothing installed)")
    return 0


def self_test() -> int:
    Image, _ = _load_pillow()
    with tempfile.TemporaryDirectory(prefix="odji-bg-test-") as tmp:
        src = os.path.join(tmp, "src.png")
        Image.new("RGB", (640, 480), (20, 40, 60)).save(src)
        home = os.path.join(tmp, "home.jpg")
        idle = os.path.join(tmp, "idle.jpg")
        prepare(src, home, idle)
        with Image.open(home) as h, Image.open(idle) as i:
            assert h.size == HOME_SIZE, h.size
            assert i.size == IDLE_SIZE, i.size
            side = (IDLE_SIZE[0] - HOME_SIZE[0]) // 2
            assert i.getpixel((side, 0)) == h.getpixel((0, 0))
            assert i.getpixel((0, 0)) == h.getpixel((side - 1, 0))
        assert slug("Aurora Sky!") == "aurora-sky"
    print("background: self-test passed")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", help="adb serial (default: only device)")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--install", metavar="IMAGE", help="prepare and push a picture")
    g.add_argument("--apply", metavar="NAME", help="select an installed picture")
    g.add_argument("--stock", action="store_true", help="use the stock pictures")
    g.add_argument("--remove", metavar="NAME", help="delete an installed picture")
    g.add_argument("--list", action="store_true", help="show installed pictures")
    g.add_argument("--self-test", action="store_true", help="offline image test")
    ap.add_argument("--name", help="install name (default: file stem)")
    ap.add_argument("--no-apply", action="store_true",
                    help="install without selecting it")
    a = ap.parse_args(argv)

    if a.self_test:
        return self_test()
    if a.install:
        return install(a.install, a.name, a.serial, not a.no_apply)
    if a.apply:
        return apply_choice(a.apply, a.serial)
    if a.stock:
        return stock(a.serial)
    if a.remove:
        return remove(a.remove, a.serial)
    if a.list:
        return list_images(a.serial)
    ap.print_help()
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main())
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        sys.exit(1)
