#!/usr/bin/env python3
"""
djAI — One-Click Permanent Analog FPV & QoL Installer (v9.1)
https://github.com/SkinyShark/djAI (based on OpenDJI, MIT License)
for DJI Goggles 3 (e3t_zv902, Firmware 01.00.1600 / 10.00.67.17).

Features:
  1. Waits automatically for USB-C / OTG connection (DUML 2ca3:0020 or ADB).
  2. Reads live firmware version via read-only DUML before rooting and checks
     compatibility (01.00.1600); warns safely if a DJI Assistant 2 update is needed.
  3. Automatically enables session ADB Root Shell (DUML 0x1b / 07 / 60..6f)
     and waits for ADB root re-enumeration.
  4. Runs a pre-flight /vendor write check and AUTO-SELECTS the writable domain:
     su can remount /vendor rw but a neverallow blocks su from writing vendor_file,
     so writes are routed through the dji_services domain (blackbox RCE, the same
     two-domain path as tools/root/vendor_push.py) with no manual steps. Remounts
     /vendor back to ro and aborts only if neither domain can write.
  5. Upgrades or freshly installs the complete permanent /vendor/odji v9.1
     djAI Analog FPV & QoL stack (zero /system writes, zero proprietary DJI blobs shipped):
       - Full local + on-device backup of stock /vendor/lib64/gps.default.so
       - Surgical 18-byte DT_NEEDED patch (libandroid_net.so -> /vendor/odji/b.so)
       - Live dlopen() + HMI pre-flight verification BEFORE touching gps.default.so
       - Full MD5 + SELinux (u:object_r:vendor_file:s0) verification
       - Native dji_services live launch + black-screen self-healing watchdog
  6. Built-in interactive maintenance menu (--menu): Uninstall, Reinstall/Repair,
     4-tier Emergency Backup Restore (including bit-exact 18-byte inverse), Status.

License: MIT (OpenDJI). Strictly RX-only. Own hardware only.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import platform
import re
import shutil
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PAYLOAD_DIR = ROOT / "payload"
BACKUPS_DIR = ROOT / "backups"
TOOLS_DIR = ROOT / "tools" if (ROOT / "tools" / "duml").is_dir() else (ROOT.parent / "tools" / "duml")

# Verified Goggles 3 (e3t_zv902) target signature
EXPECTED_DEVICE = "e3t_zv902"
VERIFIED_DJI_BUILDS = {"10.00.67.17"}       # 01.00.1600 (live-verified)
VERIFIED_INCREMENTALS = {"38460", "32055"}  # 01.00.1600 / 01.00.1400
VERIFIED_AP_IMG_MD5S = {
    "249906dccd4c0ed89625fafa3d93d1a0",  # 01.00.1600 (first verified unit)
    "a55db1ccf6da3f57ec245cc937342bc3",  # 01.00.1600 Sparrow2 ap.img sub-revision
}
VERIFIED_EW_GLS_MD5 = "6f9dbbb92ca4dc56c1e877283b8c3190"

# DUML constants (byte-identical to OpenDJI tools/root/adb_enable.py)
VENDOR_ID = 0x2CA3
PRODUCT_ID = 0x0020
HOST_ADDR = 0x2A
ADB_TARGET = 0x1B
ADB_CMD_SET = 0x07
ACK_REQ = 0x40
IFACE_TRIPLE = (0xFF, 0x43, 0x01)
EP_OUT, EP_IN = 0x04, 0x85

OLD_NEEDED = b"libandroid_net.so\x00"
NEW_NEEDED = b"/vendor/odji/b.so\x00"
assert len(OLD_NEEDED) == len(NEW_NEEDED) == 18

_T8 = bytes.fromhex(
    "005ebce2613fdd83c29c7e20a3fd1f419dc3217ffca2401e5f01e3bd3e6082dc237d9fc1421cfea0e1bf5d0380de3c62"
    "bee0025cdf81633d7c22c09e1d43a1ff4618faa427799bc584da3866e5bb5907db856739bae406581947a5fb7826c49a"
    "653bd987045ab8e6a7f91b45c6987a24f8a6441a99c7257b3a6486d85b05e7b98cd2306eedb3510f4e10f2ac2f7193cd"
    "114fadf3702ecc92d38d6f31b2ec0e50aff1134dce90722c6d33d18f0c52b0ee326c8ed0530defb1f0ae4c1291cf2d73"
    "ca947628abf517490856b4ea6937d58b5709ebb536688ad495cb2977f4aa4816e9b7550b88d6346a2b7597c94a14f6a8"
    "742ac896154ba9f7b6e80a54d7896b35"
)
_T16 = [
    0x0000, 0x1189, 0x2312, 0x329B, 0x4624, 0x57AD, 0x6536, 0x74BF, 0x8C48, 0x9DC1, 0xAF5A, 0xBED3, 0xCA6C, 0xDBE5, 0xE97E, 0xF8F7,
    0x1081, 0x0108, 0x3393, 0x221A, 0x56A5, 0x472C, 0x75B7, 0x643E, 0x9CC9, 0x8D40, 0xBFDB, 0xAE52, 0xDAED, 0xCB64, 0xF9FF, 0xE876,
    0x2102, 0x308B, 0x0210, 0x1399, 0x6726, 0x76AF, 0x4434, 0x55BD, 0xAD4A, 0xBCC3, 0x8E58, 0x9FD1, 0xEB6E, 0xFAE7, 0xC87C, 0xD9F5,
    0x3183, 0x200A, 0x1291, 0x0318, 0x77A7, 0x662E, 0x54B5, 0x453C, 0xBDCB, 0xAC42, 0x9ED9, 0x8F50, 0xFBEF, 0xEA66, 0xD8FD, 0xC974,
    0x4204, 0x538D, 0x6116, 0x709F, 0x0420, 0x15A9, 0x2732, 0x36BB, 0xCE4C, 0xDFC5, 0xED5E, 0xFCD7, 0x8868, 0x99E1, 0xAB7A, 0xBAF3,
    0x5285, 0x430C, 0x7197, 0x601E, 0x14A1, 0x0528, 0x37B3, 0x263A, 0xDECD, 0xCF44, 0xFDDF, 0xEC56, 0x98E9, 0x8960, 0xBBFB, 0xAA72,
    0x6306, 0x728F, 0x4014, 0x519D, 0x2522, 0x34AB, 0x0630, 0x17B9, 0xEF4E, 0xFEC7, 0xCC5C, 0xDDD5, 0xA96A, 0xB8E3, 0x8A78, 0x9BF1,
    0x7387, 0x620E, 0x5095, 0x411C, 0x35A3, 0x242A, 0x16B1, 0x0738, 0xFFCF, 0xEE46, 0xDCDD, 0xCD54, 0xB9EB, 0xA862, 0x9AF9, 0x8B70,
    0x8408, 0x9581, 0xA71A, 0xB693, 0xC22C, 0xD3A5, 0xE13E, 0xF0B7, 0x0840, 0x19C9, 0x2B52, 0x3ADB, 0x4E64, 0x5FED, 0x6D76, 0x7CFF,
    0x9489, 0x8500, 0xB79B, 0xA612, 0xD2AD, 0xC324, 0xF1BF, 0xE036, 0x18C1, 0x0948, 0x3BD3, 0x2A5A, 0x5EE5, 0x4F6C, 0x7DF7, 0x6C7E,
    0xA50A, 0xB483, 0x8618, 0x9791, 0xE32E, 0xF2A7, 0xC03C, 0xD1B5, 0x2942, 0x38CB, 0x0A50, 0x1BD9, 0x6F66, 0x7EEF, 0x4C74, 0x5DFD,
    0xB58B, 0xA402, 0x9699, 0x8710, 0xF3AF, 0xE226, 0xD0BD, 0xC134, 0x39C3, 0x284A, 0x1AD1, 0x0B58, 0x7FE7, 0x6E6E, 0x5CF5, 0x4D7C,
    0xC60C, 0xD785, 0xE51E, 0xF497, 0x8028, 0x91A1, 0xA33A, 0xB2B3, 0x4A44, 0x5BCD, 0x6956, 0x78DF, 0x0C60, 0x1DE9, 0x2F72, 0x3EFB,
    0xD68D, 0xC704, 0xF59F, 0xE416, 0x90A9, 0x8120, 0xB3BB, 0xA232, 0x5AC5, 0x4B4C, 0x79D7, 0x685E, 0x1CE1, 0x0D68, 0x3FF3, 0x2E7A,
    0xE70E, 0xF687, 0xC41C, 0xD595, 0xA12A, 0xB0A3, 0x8238, 0x93B1, 0x6B46, 0x7ACF, 0x4854, 0x59DD, 0x2D62, 0x3CEB, 0x0E70, 0x1FF9,
    0xF78F, 0xE606, 0xD49D, 0xC514, 0xB1AB, 0xA022, 0x92B9, 0x8330, 0x7BC7, 0x6A4E, 0x58D5, 0x495C, 0x3DE3, 0x2C6A, 0x1EF1, 0x0F78,
]

USE_COLOR = sys.stdout.isatty() and os.environ.get("NO_COLOR") is None


def c(code: str, text: str) -> str:
    return f"\033[{code}m{text}\033[0m" if USE_COLOR else text


def info(msg: str) -> None:
    print(f"{c('36;1', '[INFO]')} {msg}", flush=True)


def ok(msg: str) -> None:
    print(f"{c('32;1', '[ OK ]')} {msg}", flush=True)


def warn(msg: str) -> None:
    print(f"{c('33;1', '[WARN]')} {msg}", flush=True)


def fail(msg: str) -> None:
    print(f"{c('31;1', '[FAIL]')} {msg}", file=sys.stderr, flush=True)


def banner() -> None:
    print(c("36;1", "=" * 68))
    print(c("36;1", "   djAI — DJI Goggles 3 Analog FPV & QoL Installer (v9.1)"))
    print(c("36;1", "   https://github.com/SkinyShark/djAI | RX-Only"))
    print(c("36;1", "=" * 68))
    print()


# ---- DUML CRC & Frame helpers ----

def crc8(data: bytes) -> int:
    v = 0x77
    for b in data:
        v = _T8[(v ^ b) & 0xFF]
    return v


def crc16(data: bytes) -> int:
    v = 0x3692
    for b in data:
        v = _T16[(v ^ b) & 0xFF] ^ (v >> 8)
    return v & 0xFFFF


def duml_frame(dst: int, cmd_set: int, cmd_id: int, payload: bytes, ack: int, seq: int) -> bytes:
    body = bytes([HOST_ADDR, dst, seq & 0xFF, (seq >> 8) & 0xFF, ack, cmd_set, cmd_id]) + payload
    n = len(body) + 6
    hdr = bytes([0x55, n & 0xFF, ((n >> 8) & 0x03) | 0x04])
    hdr += bytes([crc8(hdr)])
    f = hdr + body
    c16 = crc16(f)
    return f + bytes([c16 & 0xFF, (c16 >> 8) & 0xFF])


def duml_selftest() -> None:
    want = "550e04662a1b112740076401349d"
    got = duml_frame(ADB_TARGET, ADB_CMD_SET, 0x64, b"\x01", ACK_REQ, 0x2711).hex()
    if got != want:
        raise RuntimeError(f"DUML CRC selftest failed: {got} != {want}")


# ---- Host tools discovery (ADB + PyUSB/libusb) ----

def find_adb() -> str | None:
    adb = shutil.which("adb")
    if adb:
        return adb
    candidates = [
        Path("/opt/homebrew/bin/adb"),
        Path("/usr/local/bin/adb"),
        Path.home() / "Library/Android/sdk/platform-tools/adb",
        Path.home() / "Android/Sdk/platform-tools/adb",
        Path("/usr/bin/adb"),
    ]
    if platform.system() == "Windows":
        la = os.environ.get("LOCALAPPDATA", "")
        if la:
            candidates.insert(0, Path(la) / "Android/Sdk/platform-tools/adb.exe")
        candidates.insert(0, ROOT / "platform-tools/adb.exe")
    for p in candidates:
        if p.is_file():
            return str(p)
    return None


def get_usb_backend():
    """Return a PyUSB libusb1 backend, auto-discovering Homebrew libusb on macOS."""
    try:
        import usb.backend.libusb1 as libusb1
    except ImportError:
        return None
    be = libusb1.get_backend()
    if be is not None:
        return be
    lib_candidates = [
        "/opt/homebrew/lib/libusb-1.0.dylib",
        "/usr/local/lib/libusb-1.0.dylib",
        "/usr/lib/x86_64-linux-gnu/libusb-1.0.so.0",
        "/usr/lib/aarch64-linux-gnu/libusb-1.0.so.0",
        "/usr/lib64/libusb-1.0.so.0",
    ]
    for path in lib_candidates:
        if os.path.exists(path):
            be = libusb1.get_backend(find_library=lambda _name, p=path: p)
            if be is not None:
                return be
    return None


def find_duml_usb_device():
    """Find DJI Goggles 3 (2ca3:0020) presenting DUML interface MI04 (ff/43/01, 0x04/0x85)."""
    try:
        import usb.core
    except ImportError:
        return None, None, "pyusb_missing"

    backend = get_usb_backend()
    if backend is None:
        return None, None, "libusb_missing"

    try:
        devs = list(usb.core.find(find_all=True, idVendor=VENDOR_ID, idProduct=PRODUCT_ID, backend=backend) or [])
    except Exception as exc:
        return None, None, f"usb_error:{exc}"

    for dev in devs:
        try:
            cfg = dev.get_active_configuration()
        except Exception:
            try:
                cfg = next(iter(dev), None)
            except Exception:
                cfg = None
        if cfg is None:
            continue
        for itf in cfg:
            if (itf.bInterfaceClass, itf.bInterfaceSubClass, itf.bInterfaceProtocol) == IFACE_TRIPLE:
                eps = {ep.bEndpointAddress for ep in itf}
                if EP_OUT in eps and EP_IN in eps:
                    return dev, itf, "ok"
    return None, None, "not_found"


def query_duml_firmware_version() -> tuple[str | None, str | None]:
    """Read-only DUML query (00/4F identity XML) to detect model & firmware before ADB root."""
    if not (TOOLS_DIR / "duml").is_dir():
        return None, None
    sys.path.insert(0, str(TOOLS_DIR))
    try:
        from duml.client import DumlClient
        from duml.transport import UsbTransport
    except Exception:
        return None, None

    t = None
    try:
        be = get_usb_backend()
        if be is not None and not os.environ.get("DYLD_LIBRARY_PATH"):
            os.environ["DYLD_LIBRARY_PATH"] = "/opt/homebrew/lib:/usr/local/lib"
        t = UsbTransport.find()
        cli = DumlClient(t, source=HOST_ADDR, reply_timeout=1.2)
        xml_bytes = cli.identity_xml()
        if not xml_bytes:
            return None, None
        text = xml_bytes.decode("latin-1", "replace")
        m_dev = re.search(r"<device[^>]*id=\"([^\"]+)\"", text)
        m_fw = re.search(r"formal=\"([0-9.]+)\"", text)
        if not m_fw:
            m_fw = re.search(r"<version>([0-9.]+)</version>", text)
        return (m_dev.group(1) if m_dev else None, m_fw.group(1) if m_fw else None)
    except Exception:
        return None, None
    finally:
        if t is not None:
            try:
                t.close()
            except Exception:
                pass


def enable_adb_root_via_duml(dev, itf) -> bool:
    """Send verified DUML 0x1b / 07 / 60..6f ADB root enable sequence."""
    import usb.util

    info(f"Enabling ADB root shell via DUML (USB {dev.idVendor:04x}:{dev.idProduct:04x})...")
    try:
        if platform.system() == "Linux":
            try:
                if dev.is_kernel_driver_active(itf.bInterfaceNumber):
                    dev.detach_kernel_driver(itf.bInterfaceNumber)
            except Exception:
                pass
        usb.util.claim_interface(dev, itf.bInterfaceNumber)
    except Exception as exc:
        fail(f"Could not claim DUML USB interface: {exc}")
        if platform.system() == "Darwin":
            warn("macOS tip: make sure DJI Assistant 2 is closed.")
        elif platform.system() == "Linux":
            warn("Linux tip: run with sudo or add a udev rule for 2ca3:0020.")
        elif platform.system() == "Windows":
            warn("Windows tip: install libusb-win32 / WinUSB for MI_04 via Zadig if needed.")
        return False

    disconnected = False
    try:
        for n, cid in enumerate(range(0x60, 0x70)):
            pkt = duml_frame(ADB_TARGET, ADB_CMD_SET, cid, b"\x01", ACK_REQ, 0x2711 + n)
            try:
                dev.write(EP_OUT, pkt, timeout=1000)
                print(f"    -> sent DUML 07/{cid:02x}", flush=True)
            except Exception as exc:
                ok(f"USB reconnect detected after cmd_id 0x{cid:02x} ({type(exc).__name__}) -> ADB root enabled!")
                disconnected = True
                break
            time.sleep(0.2)
            try:
                dev.read(EP_IN, 512, timeout=250)
            except Exception:
                pass
    finally:
        try:
            usb.util.dispose_resources(dev)
        except Exception:
            pass

    if not disconnected:
        warn("DUML scan finished without immediate USB disconnect — checking ADB anyway...")
    return True


# ---- ADB wrapper ----

class Adb:
    def __init__(self, adb_bin: str, serial: str | None = None):
        self.adb_bin = adb_bin
        self.serial = serial

    def _base(self) -> list[str]:
        cmd = [self.adb_bin]
        if self.serial:
            cmd += ["-s", self.serial]
        return cmd

    def devices(self) -> list[str]:
        r = subprocess.run([self.adb_bin, "devices"], capture_output=True, text=True, timeout=15)
        out = []
        for line in r.stdout.splitlines()[1:]:
            parts = line.strip().split()
            if len(parts) >= 2 and parts[1] == "device":
                out.append(parts[0])
        return out

    def shell(self, cmd: str, check: bool = True, timeout: int = 60) -> subprocess.CompletedProcess:
        r = subprocess.run(self._base() + ["shell", cmd], capture_output=True, text=True, timeout=timeout)
        if check and r.returncode != 0:
            raise RuntimeError(f"adb shell failed (rc={r.returncode}): {cmd}\n{r.stdout}{r.stderr}")
        return r

    def push(self, src: Path, dst: str, timeout: int = 60) -> None:
        r = subprocess.run(self._base() + ["push", str(src), dst], capture_output=True, text=True, timeout=timeout)
        if r.returncode != 0:
            raise RuntimeError(f"adb push failed ({src} -> {dst}):\n{r.stdout}{r.stderr}")

    def pull(self, src: str, dst: Path, timeout: int = 60) -> None:
        dst.parent.mkdir(parents=True, exist_ok=True)
        r = subprocess.run(self._base() + ["pull", src, str(dst)], capture_output=True, text=True, timeout=timeout)
        if r.returncode != 0:
            raise RuntimeError(f"adb pull failed ({src} -> {dst}):\n{r.stdout}{r.stderr}")


def file_md5(path: Path) -> str:
    h = hashlib.md5()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


# ---- Connection & Root Acquisition ----

def find_toolya() -> str | None:
    """Locate the toolya binary (grom-labs): sets SELinux Permissive via DUML devmem,
    which su cannot do (the enforce node is policy-gated). Checked: $ODJI_TOOLYA,
    PATH, then common dev/cargo locations under $HOME."""
    env = os.environ.get("ODJI_TOOLYA")
    if env and os.path.isfile(env) and os.access(env, os.X_OK):
        return env
    w = shutil.which("toolya")
    if w:
        return w
    home = Path.home()
    for pat in (
        "coding/*/toolya/target/release/toolya",
        "coding/toolya/target/release/toolya",
        "*/toolya/target/release/toolya",
        ".cargo/bin/toolya",
    ):
        for p in sorted(home.glob(pat)):
            if p.is_file() and os.access(p, os.X_OK):
                return str(p)
    return None


def ensure_selinux_permissive_via_toolya(adb: Adb) -> bool:
    """Set SELinux Permissive with toolya while the goggles are in acm,adb mode.

    toolya's `selinux` is a /dev/mem devmem write that claims the goggles' ADB USB
    interface directly — so the adb server must release that interface first
    (adb kill-server), then be restarted afterwards (adb start-server). This is the
    working recipe (same as the manual `adb kill-server; toolya selinux permissive
    --yes; adb start-server`). su cannot flip SELinux itself (the enforce node is
    policy-gated shut even to root); Permissive is what lets su write vendor_file.
    Returns True only if toolya reports success. No-op (False) if toolya is absent.
    """
    tp = find_toolya()
    if not tp:
        info("toolya not found — cannot auto-set SELinux Permissive "
             "(set $ODJI_TOOLYA=/path/to/toolya, or boot the device Permissive first).")
        return False
    info(f"Setting SELinux Permissive via toolya ({tp}) [adb server bounced for USB claim]...")
    r = None
    try:
        subprocess.run([adb.adb_bin, "kill-server"], capture_output=True, timeout=15)
        time.sleep(1)
        r = subprocess.run([tp, "selinux", "permissive", "--yes"],
                           capture_output=True, text=True, timeout=60)
        for ln in (r.stdout + r.stderr).strip().splitlines()[:8]:
            print(f"    {ln}", flush=True)
    except Exception as e:  # noqa: BLE001
        warn(f"toolya could not run ({e}).")
    finally:
        subprocess.run([adb.adb_bin, "start-server"], capture_output=True, timeout=15)
    # Re-establish the adb connection after the server bounce. The toolya USB
    # claim usually drops the device to "offline" -- so actively reconnect it
    # (adb reconnect offline) before probing, else the su write that follows this
    # call fails with "device offline" and the whole install/uninstall aborts even
    # though SELinux is now Permissive.
    for _ in range(20):
        time.sleep(1)
        try:
            subprocess.run([adb.adb_bin, "reconnect", "offline"],
                           capture_output=True, timeout=10)
        except Exception:  # noqa: BLE001
            pass
        devs = adb.devices()
        if devs:
            adb.serial = adb.serial if (adb.serial and adb.serial in devs) else devs[0]
            if adb.shell("id", check=False, timeout=10).returncode == 0:
                break
    if r is not None and r.returncode == 0:
        ok("toolya reports SELinux set Permissive.")
        return True
    # toolya's immediate read_enforce() can flap on G3 (e.g. falling back to static
    # ro.boot.selinux) even when the devmem poke actually succeeded — verify via ADB!
    enf = adb.shell(
        "getenforce 2>/dev/null || cat /sys/fs/selinux/enforce 2>/dev/null || true",
        check=False,
        timeout=10,
    ).stdout.strip().lower()
    if enf in ("permissive", "0"):
        ok("SELinux confirmed Permissive via ADB after toolya poke!")
        return True
    warn("toolya did not confirm SELinux Permissive (will still re-probe /vendor write).")
    return r is not None


def wait_for_goggles_adb_root(adb_bin: str, serial: str | None, skip_fw_check: bool, assume_yes: bool) -> Adb:
    adb = Adb(adb_bin, serial)
    info("Waiting for DJI Goggles 3 over USB-C / OTG (ADB or standard DJI mode)...")
    print("    -> Power on the goggles and connect them with a USB-C data cable.", flush=True)
    print("    -> Press Ctrl+C to cancel.\n", flush=True)

    warned_usb_deps = False
    spinner = "|/-\\"
    tick = 0

    while True:
        # 1. Check if ADB device is already online
        devs = adb.devices()
        if serial and serial in devs:
            target_serial = serial
        elif not serial and devs:
            target_serial = devs[0]
        else:
            target_serial = None

        if target_serial:
            adb.serial = target_serial
            r = adb.shell("id", check=False, timeout=10)
            if r.returncode == 0 and "uid=0" in r.stdout:
                print("\r" + " " * 70 + "\r", end="", flush=True)
                ok(f"ADB root shell connected! (serial={target_serial}, {r.stdout.strip()})")
                return adb
            elif r.returncode == 0:
                warn(f"ADB device found ({target_serial}) without root ({r.stdout.strip()}). Trying adb root...")
                subprocess.run([adb_bin, "-s", target_serial, "root"], capture_output=True, timeout=10)
                time.sleep(2)
                continue

        # 2. Check if Goggles 3 is connected in standard USB/OTG DUML mode (2ca3:0020)
        dev, itf, st = find_duml_usb_device()
        if st == "ok" and dev is not None and itf is not None:
            print("\r" + " " * 70 + "\r", end="", flush=True)
            ok("DJI Goggles detected in USB-OTG / DUML mode (2ca3:0020)!")

            info("Reading model & firmware version via DUML (read-only)...")
            duml_dev, duml_fw = query_duml_firmware_version()
            if duml_dev or duml_fw:
                info(f"DUML identity: device={duml_dev or 'unknown'}, firmware={duml_fw or 'unknown'}")
                if duml_fw and duml_fw not in ("01.00.1600", "01.00.1400") and not skip_fw_check:
                    warn(f"Detected firmware '{duml_fw}' differs from verified firmware '01.00.1600'!")
                    print()
                    print(c("33;1", "  RECOMMENDATION: Update DJI Goggles 3 to firmware 01.00.1600 first"))
                    print(c("33;1", "  using 'DJI Assistant 2 (Consumer Drones Series)'."))
                    print(c("33;1", "  (This open-source installer intentionally ships zero proprietary"))
                    print(c("33;1", "   DJI firmware images.)"))
                    print()
                    if not assume_yes:
                        ans = input("  Continue enabling ADB root / checking device anyway? [y/N]: ").strip().lower()
                        if ans not in ("y", "yes"):
                            raise SystemExit("Cancelled — please update to firmware 01.00.1600 via DJI Assistant 2 first.")
            dev, itf, st = find_duml_usb_device()
            if st == "ok" and dev is not None and itf is not None:
                enable_adb_root_via_duml(dev, itf)
                info("Waiting up to 30 s for ADB root re-enumeration after USB reconnect...")
                for _ in range(30):
                    time.sleep(1)
                    devs = adb.devices()
                    if devs:
                        adb.serial = serial if (serial and serial in devs) else devs[0]
                        r = adb.shell("id", check=False, timeout=10)
                        if r.returncode == 0 and "uid=0" in r.stdout:
                            ok(f"ADB root shell active! (serial={adb.serial}, {r.stdout.strip()})")
                            return adb
                warn("ADB not online yet — continuing to wait for USB-C / OTG...")
        elif st in ("pyusb_missing", "libusb_missing") and not warned_usb_deps:
            print("\r" + " " * 70 + "\r", end="", flush=True)
            if st == "pyusb_missing":
                warn("Python package 'pyusb' not found (only needed if ADB is not already active).")
                warn("Install: pip3 install pyusb")
            else:
                warn("'libusb' not found (only needed if ADB is not already active).")
                if platform.system() == "Darwin":
                    warn("macOS fix: brew install libusb")
            warned_usb_deps = True

        print(f"\r  [{spinner[tick % 4]}] Waiting for DJI Goggles 3 (USB-C / OTG or ADB)... ", end="", flush=True)
        tick += 1
        time.sleep(0.8)


# ---- Payload & Device Verification ----

REQUIRED_PAYLOAD = [
    "s2_ap_hook_g3.bin",
    "s2_ap_hook.bin",
    "s2_ap_hook_tg.bin",
    "s2_sdr_daemon",
    "s2_usb3_ctl",
    "die_probe",
    "b.so",
    "libodji_loader.so",
    "s2_rf_switch.sh",
    "odji_boot.sh",
    "uninstall.sh",
    "test_dlopen_gps",
    "mods/mod_display_hook.so",
    "mods/mod_input_guard.so",
    "mods/mod_analog_menu.so",
    "mods/mod_sdr_view.so",
    "mods/mod_switch_aircraft.so",
    "mods/mod_sounds.so",
    "mods/mod_background.so",
    "mods/mod_cal_hide.so",
]


def verify_local_payload() -> dict[str, str]:
    info("Verifying local v9.1 djAI installer payload...")
    hashes: dict[str, str] = {}
    for rel in REQUIRED_PAYLOAD:
        p = PAYLOAD_DIR / rel
        if not p.is_file():
            raise SystemExit(f"ERROR: Missing payload file: {p}")
        hashes[rel] = file_md5(p)
    # 24 KiB is the size of the hook's ITCM region (sdr/s2_ap_hook.ld) and the limit the
    # on-device loader enforces (sdr/s2_rf_switch.sh).
    hook_sz = (PAYLOAD_DIR / "s2_ap_hook_g3.bin").stat().st_size
    if hook_sz > 24576:
        raise SystemExit(f"ERROR: s2_ap_hook_g3.bin exceeds 24 KiB limit ({hook_sz} > 24576 B)")
    tg_sz = (PAYLOAD_DIR / "s2_ap_hook_tg.bin").stat().st_size
    if tg_sz > 24576:
        raise SystemExit(f"ERROR: s2_ap_hook_tg.bin exceeds 24 KiB limit ({tg_sz} > 24576 B)")
    ok(f"All {len(REQUIRED_PAYLOAD)} payload files verified (M7 hook: {hook_sz} B <= 24576 B).")
    return hashes


def check_device_compatibility(adb: Adb, skip_fw_check: bool, assume_yes: bool) -> dict[str, str]:
    info("Checking goggles model, firmware version, and partitions...")
    prod = adb.shell("getprop ro.product.device").stdout.strip()
    dji_ver = adb.shell("getprop ro.dji.build.version").stdout.strip()
    inc = adb.shell("getprop ro.build.version.incremental").stdout.strip()
    ap_md5 = adb.shell("md5sum /vendor/modem_firmware/sparrow2/ap.img 2>/dev/null || true").stdout.strip().split()
    ew_md5 = adb.shell("md5sum /system/lib64/libew_gls.so 2>/dev/null || true").stdout.strip().split()
    ap_hash = ap_md5[0] if ap_md5 else ""
    ew_hash = ew_md5[0] if ew_md5 else ""

    vendor_mount = adb.shell("mount | grep ' /vendor ' || true").stdout.strip()
    vendor_avail_kb = adb.shell("df -k /vendor | tail -n 1").stdout.strip().split()

    print(f"    Device           : {prod}")
    print(f"    DJI Build        : {dji_ver} (incremental {inc})")
    print(f"    Sparrow2 ap.img  : {ap_hash or 'unknown'}")
    print(f"    libew_gls.so     : {ew_hash or 'unknown'}")
    print(f"    /vendor Mount    : {vendor_mount}")

    if prod != EXPECTED_DEVICE:
        raise SystemExit(
            f"ABORT: This installer is exclusively for DJI Goggles 3 ({EXPECTED_DEVICE}); "
            f"detected '{prod}'."
        )
    if "/dev/block/dm-" in vendor_mount or "/vendor" not in vendor_mount:
        raise SystemExit(f"ABORT: Unexpected /vendor mount (dm-verity?): {vendor_mount}")

    try:
        avail_kb = int(vendor_avail_kb[3])
        if avail_kb < 5120:
            raise SystemExit(f"ABORT: Insufficient free space on /vendor ({avail_kb} KB < 5 MB).")
    except (IndexError, ValueError):
        pass

    # Core identity of the firmware: DJI build, incremental and the libew_gls.so the boot
    # hook actually interacts with. If these match, it is firmware 01.00.1600.
    fw_core = (
        dji_ver in VERIFIED_DJI_BUILDS
        and inc in VERIFIED_INCREMENTALS
        and (not ew_hash or ew_hash == VERIFIED_EW_GLS_MD5)
    )
    ap_known = (not ap_hash or ap_hash in VERIFIED_AP_IMG_MD5S)
    if fw_core and ap_known:
        ok("Verified DJI Goggles 3 firmware 01.00.1600 (10.00.67.17 / 38460) confirmed!")
    elif fw_core:
        # Correct firmware, but the Sparrow2 ap.img is a different (known-good) 01.00.1600
        # sub-revision. The install patches gps.default.so only and never touches ap.img,
        # so this is safe — warn, do not abort.
        warn(f"Sparrow2 ap.img md5 ({ap_hash}) is a different 01.00.1600 sub-revision;")
        warn("DJI build, incremental and libew_gls.so all match — the install does not")
        warn("touch ap.img, so continuing is safe.")
    else:
        warn("Installed firmware differs from the verified 01.00.1600 (10.00.67.17 / 38460) build!")
        warn("Please update Goggles 3 to 01.00.1600 via 'DJI Assistant 2 (Consumer Drones Series)' first.")
        if not skip_fw_check:
            if assume_yes:
                raise SystemExit("ABORT due to firmware mismatch (use --skip-fw-check to override).")
            ans = input("  Continue installation at your own risk anyway? [y/N]: ").strip().lower()
            if ans not in ("y", "yes"):
                raise SystemExit("Safely cancelled — no changes were written to the goggles.")

    return {"prod": prod, "dji_ver": dji_ver, "inc": inc}


def _su_can_write_vendor(adb: Adb) -> tuple[bool, str]:
    """su: remount rw and try to create+delete a flat probe file in /vendor root."""
    probe = adb.shell(
        "mount -o remount,rw /vendor && "
        "touch /vendor/.odji_rw_probe && rm -f /vendor/.odji_rw_probe",
        check=False,
    )
    return probe.returncode == 0, (probe.stdout + probe.stderr).strip()


def _load_rce():
    """Import the dji_services blackbox-RCE runner from tools/root/vendor_push.py.

    That runner (DUML 0x5d / 0x19 / 0x31) executes commands inside the
    u:r:dji_services:s0 domain, which — unlike su — is permitted to write
    vendor_file. Returns the rce_cmd callable, or None if it can't be loaded.
    """
    import importlib.util
    vp = ROOT.parent / "tools" / "root" / "vendor_push.py"
    if not vp.is_file():
        return None
    try:
        spec = importlib.util.spec_from_file_location("odji_vendor_push", vp)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return getattr(mod, "rce_cmd", None)
    except Exception:  # noqa: BLE001 - optional dependency; fall back to su path
        return None


def _dji_can_write_vendor(adb: Adb) -> tuple[bool, str]:
    """dji_services (via blackbox RCE): remount rw as su, then write+verify+rm a
    flat probe file in /vendor root from the dji_services domain."""
    if adb._rce is None:
        return False, "blackbox RCE runner unavailable (tools/root/vendor_push.py or duml transport missing)"
    adb.shell("mount -o remount,rw /vendor", check=False)
    rc, out, err = adb._rce("touch /vendor/.odji_rw_probe", serial=adb.serial, timeout=30)
    if rc != 0:
        return False, f"dji_services RCE not reachable ({err or out})"
    seen = adb.shell("[ -e /vendor/.odji_rw_probe ] && echo YES || echo NO", check=False).stdout.strip()
    adb._rce("rm -f /vendor/.odji_rw_probe", serial=adb.serial, timeout=30)
    return seen == "YES", "" if seen == "YES" else "dji_services could not create a file in /vendor root"


def vendor_write(adb: Adb, body: str, *, keep_ro: bool = True) -> None:
    """Run a /vendor write script in the domain that can actually write vendor_file.

    su owns `mount -o remount` but a neverallow blocks su from writing vendor_file;
    dji_services can write vendor_file but can't remount. So: su remounts rw, the
    file ops run in the domain the pre-flight selected (dji_services via RCE when
    su can't write), then su remounts ro. Verify the result afterwards with su
    (su CAN read vendor_file) — the RCE reply only carries a status byte.
    """
    adb.shell("mount -o remount,rw /vendor", check=False)
    try:
        if getattr(adb, "vendor_via_rce", False):
            oneline = " && ".join(
                ln.strip() for ln in body.strip().splitlines()
                if ln.strip() and ln.strip() != "set -e"
            )
            rc, out, err = adb._rce(oneline, serial=adb.serial, timeout=180)
            if rc != 0:
                raise RuntimeError(f"dji_services /vendor write failed (rc={rc}): {err}\n{out}")
        else:
            adb.shell("set -e\n" + body)
    finally:
        if keep_ro:
            adb.shell("sync; mount -o remount,ro /vendor 2>/dev/null || true", check=False)
        else:
            adb.shell("sync", check=False)


def check_vendor_writable(adb: Adb) -> None:
    """
    Pre-flight: pick the domain that can write vendor_file, with NO manual steps.

    On the Goggles 3 (Android 9) the su cp/mkdir/mv install only works when SELinux
    is PERMISSIVE: Enforcing has a neverallow on su writing vendor_file, and su can't
    flip SELinux itself (the enforce node is policy-gated shut even to root). So:
      1. if su can already write (Permissive), use it;
      2. else set Permissive with toolya (devmem over the adb USB interface) and retry su;
      3. else fall back to the dji_services blackbox RCE (adb.vendor_via_rce);
      4. else abort, restoring /vendor ro.
    """
    if not hasattr(adb, "_rce"):
        adb._rce = _load_rce()
    adb.vendor_via_rce = False

    info("Checking /vendor write permissions (SELinux pre-flight)...")

    # 1. Does su already have vendor_file write? (true when SELinux is Permissive.)
    su_ok, su_err = _su_can_write_vendor(adb)
    if su_ok:
        adb.shell("mount -o remount,ro /vendor 2>/dev/null || true", check=False)
        ok("/vendor write pre-flight passed (SELinux Permissive — su writes vendor_file).")
        return

    # 2. Enforcing: set SELinux Permissive via toolya (devmem over the adb USB iface),
    #    then re-probe su. This is the path the original manual install used.
    info("su cannot write vendor_file (SELinux Enforcing); setting Permissive via toolya...")
    if ensure_selinux_permissive_via_toolya(adb):
        su_ok, su_err = _su_can_write_vendor(adb)
        if su_ok:
            adb.shell("mount -o remount,ro /vendor 2>/dev/null || true", check=False)
            ok("/vendor write pre-flight passed (SELinux set Permissive via toolya — su writes).")
            return

    # 3. Last-resort fallback: write via the dji_services domain (blackbox RCE).
    info("su still cannot write; trying the dji_services RCE write path as a fallback...")
    dji_ok, dji_err = _dji_can_write_vendor(adb)
    adb.shell("sync; mount -o remount,ro /vendor 2>/dev/null || true", check=False)
    if dji_ok:
        adb.vendor_via_rce = True
        ok("/vendor write pre-flight passed (two-domain: su remount + dji_services write).")
        return

    # Neither domain can write — restore ro and abort with the real reason.
    ctx = adb.shell("id -Z 2>/dev/null || id", check=False).stdout.strip()
    raise SystemExit(
        "ABORT: /vendor is not writable — SELinux is still Enforcing (remounted back to ro).\n"
        f"  Context  : {ctx}\n"
        f"  su write : denied ({su_err or 'neverallow on vendor_file'})\n"
        "  Reason   : The su cp/mkdir/mv install only works when SELinux is PERMISSIVE. su\n"
        "             cannot flip SELinux itself (enforce node policy-gated shut even to root).\n"
        "             Permissive is set by toolya (devmem over the adb USB interface); the\n"
        "             installer tried that here and su still could not write.\n\n"
        "  Fix      : ensure toolya is findable and working, then re-run the installer:\n"
        "             1. Locate toolya (set ODJI_TOOLYA=/path/to/toolya if not on PATH).\n"
        "             2. Confirm it works manually (goggles in acb,adb/root-adb mode):\n"
        "                  adb kill-server && toolya selinux permissive --yes && adb start-server\n"
        "                  adb shell getenforce        # expect: Permissive\n"
        "             3. Re-run:  ./install.sh --reinstall\n"
        "             If toolya can't claim USB, close DJI Assistant 2 / other adb clients.\n"
        "             (Permissive is per-session — it resets on reboot; the installer re-applies\n"
        "             it each run.)\n\n"
        "  Alternative (no /vendor writes, session-only volatile Analog FPV):\n"
        "    ../sdr/odji_analog_start.sh"
    )


def is_valid_stock_gps(raw: bytes) -> bool:
    """Validate that raw bytes are an unpatched 64-bit ELF with the original libandroid_net.so slot."""
    return len(raw) >= 4096 and raw[:4] == b"\x7fELF" and OLD_NEEDED in raw and NEW_NEEDED not in raw


def find_existing_stock_backup(adb: Adb, tmp_pull: Path) -> tuple[bytes, str] | None:
    """Search local backups/ and on-device backup locations for a verified unpatched stock gps.default.so."""
    local_baks = sorted(BACKUPS_DIR.glob("*/gps.default.so.stock"), reverse=True)
    for p in local_baks:
        if "restore_tmp_" in str(p):
            continue
        try:
            raw = p.read_bytes()
            if is_valid_stock_gps(raw):
                return raw, f"Local backup ({p})"
        except OSError:
            continue

    for dev_bak in (
        "/data/local/tmp/odji_backup/gps.default.so.stock",
        "/vendor/odji/gps.default.so.stock",
        "/data/local/tmp/odji_v71_bak/gps.default.so.stock",
    ):
        if adb.shell(f"[ -f {dev_bak} ] && echo YES || echo NO", check=False).stdout.strip() == "YES":
            try:
                adb.pull(dev_bak, tmp_pull)
                raw = tmp_pull.read_bytes()
                if is_valid_stock_gps(raw):
                    return raw, f"On-device backup ({dev_bak})"
            except Exception:
                continue
    return None


def prepare_gps_hook(adb: Adb, backup_dir: Path, force_reinstall: bool = False) -> tuple[Path, Path, bool]:
    """
    Pull /vendor/lib64/gps.default.so, save verified stock backup, and produce
    the surgically patched copy (ONLY 18 bytes in .dynstr: libandroid_net.so -> /vendor/odji/b.so).
    Returns (stock_path, patched_path, already_patched).
    """
    info("Backing up /vendor/lib64/gps.default.so and validating ELF structure...")
    pulled = backup_dir / "gps.default.so.current"
    adb.pull("/vendor/lib64/gps.default.so", pulled)
    raw = pulled.read_bytes()

    if NEW_NEEDED in raw:
        ok("Existing OpenDJI boot hook detected in /vendor/lib64/gps.default.so (upgrade/repair mode)!")
        stock_path = backup_dir / "gps.default.so.stock"
        found = find_existing_stock_backup(adb, backup_dir / "gps.default.so.probe")
        (backup_dir / "gps.default.so.probe").unlink(missing_ok=True)
        if found:
            stock_bytes, bak_src = found
            stock_path.write_bytes(stock_bytes)
            ok(f"Verified stock backup found: {bak_src}")
        else:
            idx = raw.index(NEW_NEEDED)
            restored = bytearray(raw)
            restored[idx : idx + 18] = OLD_NEEDED
            stock_path.write_bytes(restored)
            ok(f"Stock backup reconstructed via bit-exact 18-byte inverse (offset 0x{idx:x}).")

        (backup_dir / "SHA256SUMS.txt").write_text(
            f"{file_sha256(stock_path)}  gps.default.so.stock\n"
            f"MD5: {file_md5(stock_path)}\n",
            encoding="utf-8",
        )
        s_raw = stock_path.read_bytes()
        s_idx = s_raw.index(OLD_NEEDED)
        rebuilt_patched = bytearray(s_raw)
        rebuilt_patched[s_idx : s_idx + 18] = NEW_NEEDED
        patched_path = backup_dir / "gps.default.so.patched"
        patched_path.write_bytes(rebuilt_patched)
        ok(f"Stock backup saved: {stock_path} (MD5={file_md5(stock_path)})")
        return stock_path, patched_path, True

    if OLD_NEEDED not in raw:
        if force_reinstall:
            found = find_existing_stock_backup(adb, backup_dir / "gps.default.so.probe")
            (backup_dir / "gps.default.so.probe").unlink(missing_ok=True)
            if found:
                raw, bak_src = found
                warn(f"Live /vendor/lib64/gps.default.so has unexpected format — repairing from {bak_src}!")
            else:
                raise SystemExit(
                    "ABORT: Expected unused DT_NEEDED slot 'libandroid_net.so' not found in "
                    "/vendor/lib64/gps.default.so and no valid stock backup is available!"
                )
        else:
            raise SystemExit(
                "ABORT: Expected unused DT_NEEDED slot 'libandroid_net.so' not found in "
                "/vendor/lib64/gps.default.so — aborting safely!"
            )

    # Clean-state guard: only ever capture a backup from, and patch on top of, a
    # library that is verified stock. If the live gps.default.so is not clean stock
    # (e.g. already patched by another analog mod that kept the libandroid_net.so
    # slot), refuse -- never save a foreign-patched file as our "stock" backup
    # (that would poison every future restore) and never stack a second patch.
    if not is_valid_stock_gps(raw):
        raise SystemExit(
            "ABORT: /vendor/lib64/gps.default.so is not a clean stock library — it "
            "may already be patched by a different analog mod. Restore stock "
            "firmware (DJI Assistant 2) before installing djAI."
        )

    stock_path = backup_dir / "gps.default.so.stock"
    stock_path.write_bytes(raw)
    (backup_dir / "SHA256SUMS.txt").write_text(
        f"{file_sha256(stock_path)}  gps.default.so.stock\n"
        f"MD5: {file_md5(stock_path)}\n",
        encoding="utf-8",
    )

    idx = raw.index(OLD_NEEDED)
    patched = bytearray(raw)
    patched[idx : idx + 18] = NEW_NEEDED
    assert len(patched) == len(raw)
    patched_path = backup_dir / "gps.default.so.patched"
    patched_path.write_bytes(patched)
    ok(f"Original stock backup saved: {stock_path} (MD5={file_md5(stock_path)})")
    ok(f"Surgical 18-byte patch built (offset 0x{idx:x}, identical size {len(patched)} B).")
    return stock_path, patched_path, False


def stop_existing_analog_safely(adb: Adb) -> None:
    """NEVER pkill s2_sdr_daemon mid-fieldfm: revert to digital first!"""
    running = adb.shell("pidof s2_sdr_daemon 2>/dev/null || true").stdout.strip()
    if not running:
        return
    info("Running s2_sdr_daemon detected — reverting cleanly to stock digital mode first...")
    adb.shell(
        "echo 'set-mode digital' >> /data/local/tmp/odji/analog.cmd 2>/dev/null || true; "
        "sleep 5.5; pkill -x s2_sdr_daemon 2>/dev/null || true; sleep 0.5",
        check=False,
        timeout=25,
    )
    ok("Previous s2_sdr_daemon stopped cleanly.")


def run_install(
    adb: Adb,
    hashes: dict[str, str],
    dry_run: bool,
    skip_fw_check: bool,
    assume_yes: bool,
    force_reinstall: bool = False,
) -> None:
    check_device_compatibility(adb, skip_fw_check, assume_yes)

    # Clean-device gate: a fresh permanent install only proceeds on goggles that
    # carry no analog mod yet. If /vendor already holds an install (djAI's own or a
    # foreign one), stop -- a repair must go through --reinstall, and a different
    # mod must be removed with its own uninstaller and rebooted to stock first.
    # Skipped for --reinstall, which is the intended path for an existing install.
    if not force_reinstall:
        dirty = adb.shell(
            "( [ -d /vendor/odji ] || [ -e /vendor/lib64/libodji_boot.so ] ) && echo DIRTY || echo CLEAN",
            check=False,
        ).stdout.strip()
        if dirty == "DIRTY":
            raise SystemExit(
                "ABORT: these goggles are not clean — an analog mod is already "
                "installed (/vendor/odji present). If it is djAI, use Repair / "
                "reinstall. If it is a different mod, uninstall it with its own tool "
                "and reboot to stock before installing djAI."
            )

    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    safe_ser = re.sub(r"[^A-Za-z0-9_-]", "_", adb.serial or "g3")
    backup_dir = BACKUPS_DIR / f"{safe_ser}_{ts}"
    backup_dir.mkdir(parents=True, exist_ok=True)

    stock_gps, patched_gps, already_patched = prepare_gps_hook(adb, backup_dir, force_reinstall=force_reinstall)

    if dry_run:
        mode_lbl = "REINSTALL DRY-RUN" if force_reinstall else "DRY-RUN"
        ok(f"{mode_lbl} complete — all checks passed, nothing written to /vendor!")
        return

    # Fail fast BEFORE touching runtime files or /vendor if SELinux blocks vendor_file writes
    check_vendor_writable(adb)

    stop_existing_analog_safely(adb)
    if force_reinstall:
        info("Reinstall/Repair mode: clearing stale runtime & crash-guard files...")
        adb.shell(
            "rm -f /data/local/tmp/odji/DISABLED /data/local/tmp/odji/state /data/local/tmp/odji/.boot_id "
            "/tmp/odji-rf-popup.txt /tmp/odji-rf-popup.tmp /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-shm.bin",
            check=False,
        )

    # Stage under /data/dji (system_data_file): su can push here AND the
    # dji_services domain can read it (it cannot read /data/local/tmp shell_data_file),
    # so the same staging dir works whichever domain performs the /vendor write.
    stage = "/data/dji/odji_install_stage"
    info("Pushing djAI v9.1 files to temporary staging folder on the goggles...")
    adb.shell(f"mkdir -p /data/dji; rm -rf {stage} && mkdir -p {stage}/mods {stage}/themes {stage}/bg /data/local/tmp/odji_backup")

    for rel in REQUIRED_PAYLOAD:
        adb.push(PAYLOAD_DIR / rel, f"{stage}/{rel}")
    themes_src = PAYLOAD_DIR / "themes"
    if themes_src.is_dir():
        for entry in sorted(themes_src.iterdir()):
            adb.push(entry, f"{stage}/themes/{entry.name}")
    bg_src = PAYLOAD_DIR / "bg"
    if bg_src.is_dir():
        for entry in sorted(bg_src.iterdir()):
            if entry.is_file():
                adb.push(entry, f"{stage}/bg/{entry.name}")

    adb.push(stock_gps, f"{stage}/gps.default.so.stock")
    adb.push(stock_gps, "/data/local/tmp/odji_backup/gps.default.so.stock")
    adb.push(patched_gps, f"{stage}/gps.default.so.patched")
    ok("All files staged on the goggles.")

    # Phase 1: Install /vendor/odji/* (WITHOUT touching /vendor/lib64/gps.default.so yet!)
    info("Installing /vendor/odji/ (djAI v9.1 low-latency stack + QoL mods + wallpapers + boot hook)...")
    # One command per line (no `\` continuations): vendor_write joins these with
    # ` && ` when the dji_services RCE performs the write. chcon is `|| true`
    # because files created by dji_services already inherit the vendor_file label.
    install_odji_cmd = f"""rm -rf /vendor/odji
mkdir -p /vendor/odji/mods /vendor/odji/themes /vendor/odji/bg
cp {stage}/s2_ap_hook_g3.bin /vendor/odji/
cp {stage}/s2_ap_hook.bin /vendor/odji/
cp {stage}/s2_ap_hook_tg.bin /vendor/odji/
cp {stage}/s2_sdr_daemon /vendor/odji/
cp {stage}/s2_usb3_ctl /vendor/odji/
cp {stage}/die_probe /vendor/odji/
cp {stage}/b.so /vendor/odji/
cp {stage}/libodji_loader.so /vendor/odji/
cp {stage}/s2_rf_switch.sh /vendor/odji/
cp {stage}/odji_boot.sh /vendor/odji/
cp {stage}/uninstall.sh /vendor/odji/
cp {stage}/gps.default.so.stock /vendor/odji/
sh -c "cp {stage}/djai_cast {stage}/djai_share.sh /vendor/odji/ 2>/dev/null && chmod 755 /vendor/odji/djai_cast /vendor/odji/djai_share.sh || true"
cp {stage}/mods/*.so /vendor/odji/mods/
sh -c "cp -r {stage}/themes/* /vendor/odji/themes/ 2>/dev/null || true"
sh -c "cp {stage}/bg/*.jpg {stage}/bg/*.rgb /vendor/odji/bg/ 2>/dev/null || true"
chmod 755 /vendor/odji /vendor/odji/mods /vendor/odji/themes /vendor/odji/bg /vendor/odji/s2_sdr_daemon /vendor/odji/s2_usb3_ctl /vendor/odji/die_probe /vendor/odji/s2_rf_switch.sh /vendor/odji/odji_boot.sh /vendor/odji/uninstall.sh
chmod 644 /vendor/odji/*.bin /vendor/odji/b.so /vendor/odji/libodji_loader.so /vendor/odji/gps.default.so.stock /vendor/odji/mods/*.so
sh -c "chmod 644 /vendor/odji/bg/*.jpg /vendor/odji/bg/*.rgb 2>/dev/null || true"
sh -c "chcon -R u:object_r:vendor_file:s0 /vendor/odji || true\""""
    vendor_write(adb, install_odji_cmd, keep_ro=True)

    # Verify MD5 of every installed binary in /vendor/odji/
    info("Verifying MD5 checksums of all installed /vendor/odji files...")
    check_list = [r for r in REQUIRED_PAYLOAD if r != "test_dlopen_gps"]
    remote_md5_out = adb.shell(
        "md5sum " + " ".join(f"/vendor/odji/{r}" for r in check_list)
    ).stdout
    remote_hashes = {}
    for line in remote_md5_out.splitlines():
        parts = line.strip().split()
        if len(parts) >= 2:
            remote_hashes[parts[1]] = parts[0]
    for rel in check_list:
        got = remote_hashes.get(f"/vendor/odji/{rel}")
        want = hashes[rel]
        if got != want:
            raise RuntimeError(f"MD5 mismatch on /vendor/odji/{rel}: {got} != {want}")
    ok(f"All {len(check_list)} MD5 checksums on /vendor/odji/ match exactly!")

    # Phase 2: Live dlopen pre-flight test BEFORE touching /vendor/lib64/gps.default.so
    info("Running live pre-flight test (dlopen + HMI + /vendor/odji/b.so)...")
    adb.shell(f"chmod 755 {stage}/test_dlopen_gps")
    dl_res = adb.shell(f"{stage}/test_dlopen_gps {stage}/gps.default.so.patched")
    for line in dl_res.stdout.strip().splitlines():
        print(f"    {line}")
    if "libodji_boot.so loaded in process: YES" not in dl_res.stdout or "id=gps" not in dl_res.stdout:
        raise RuntimeError("Pre-flight dlopen test failed — /vendor/lib64/gps.default.so left untouched!")
    ok("Pre-flight dlopen test passed (HMI=gps, /vendor/odji/b.so loaded)!")

    # Phase 3: Atomically install patched /vendor/lib64/gps.default.so
    if (not already_patched) or force_reinstall:
        info("Installing/repairing surgical 18-byte boot hook in /vendor/lib64/gps.default.so...")
        want_gps_md5 = file_md5(patched_gps)
        # /vendor/lib64 is an existing dir, so a flat-file write there is permitted
        # for dji_services; vendor_write routes it through the selected domain.
        vendor_write(adb, f"""cp {stage}/gps.default.so.patched /vendor/lib64/gps.default.so.new
chmod 644 /vendor/lib64/gps.default.so.new
sh -c "chcon u:object_r:vendor_file:s0 /vendor/lib64/gps.default.so.new || true"
sync
mv -f /vendor/lib64/gps.default.so.new /vendor/lib64/gps.default.so""", keep_ro=False)
        got_gps_md5 = adb.shell("md5sum /vendor/lib64/gps.default.so").stdout.strip().split()[0]
        if got_gps_md5 != want_gps_md5:
            raise RuntimeError(f"MD5 mismatch on /vendor/lib64/gps.default.so: {got_gps_md5} != {want_gps_md5}")
        adb.shell(f"{stage}/test_dlopen_gps /vendor/lib64/gps.default.so")
        ro_res = adb.shell("mount -o remount,ro /vendor", check=False)
        if ro_res.returncode == 0:
            ok("/vendor remounted read-only (ro).")
        else:
            info("/vendor flushed via sync (dji_sys keeps the old inode mapped until reboot; mounts ro automatically on reboot).")
        ok(f"/vendor/lib64/gps.default.so installed & verified (MD5={got_gps_md5}).")
    else:
        ok("/vendor/lib64/gps.default.so already had the OpenDJI hook active — kept unchanged.")

    adb.shell(f"rm -rf {stage}")

    # Phase 4: Launch modded UI + daemon live right now (in native dji_services domain)
    info("Starting Analog FPV stack live (in native dji_services context)...")
    adb.shell(
        "rm -f /data/local/tmp/odji/DISABLED /data/local/tmp/odji/state /data/local/tmp/odji/boot.log "
        "/data/local/tmp/odji/loader.log /data/local/tmp/odji/switch-aircraft.log; "
        "for f in /data/local/tmp/odji/bg/*.jpg; do "
        "  [ -f \"$f\" ] || continue; "
        "  case \"$(basename \"$f\")\" in "
        "    analg3n_*) ;; "
        "    *_topo.jpg|*_topo_clean.jpg|*_obsidian.jpg|*_radar.jpg|*_night_grid.jpg|*_carbon.jpg|*_horizon.jpg) rm -f \"$f\" ;; "
        "  esac; "
        "done; "
        "touch /data/local/tmp/odji/MANUAL_UI_STOP; pkill -x dji_glasses 2>/dev/null || true; "
        "sleep 0.5; setprop dji.glasses_service 1; sleep 2.5; "
        "rm -f /data/local/tmp/odji/MANUAL_UI_STOP; "
        "(runcon u:r:dji_services:s0 /system/bin/sh /vendor/odji/odji_boot.sh >/dev/null 2>&1 </dev/null &)",
        check=False,
        timeout=25,
    )
    time.sleep(6.5)

    loader_log = adb.shell("cat /data/local/tmp/odji/loader.log 2>/dev/null || true", check=False).stdout
    sa_log = adb.shell("cat /data/local/tmp/odji/switch-aircraft.log 2>/dev/null || true", check=False).stdout
    procs = adb.shell("ps -AZ | grep -E 's2_sdr_daemon|dji_glasses' | grep -v grep || true", check=False).stdout
    frames = adb.shell("cat /data/local/tmp/odji/frames 2>/dev/null || true", check=False).stdout.strip()

    print()
    m_loaded = re.search(r"mods loaded:\s*(\d+)", loader_log)
    n_loaded = int(m_loaded.group(1)) if m_loaded else 0
    if n_loaded >= 8 and "Analog FPV' hook ACTIVE" in sa_log and "s2_sdr_daemon" in procs:
        ok(f"Live verification PASSED! All {n_loaded} UI/QoL mods + s2_sdr_daemon are active.")
        if frames:
            ok(f"Display render health: {frames}")
    else:
        warn("Live UI restart could not be fully verified from this shell —")
        warn("power-cycle the goggles once and the boot hook will activate automatically.")

    print()
    print(c("32;1", "=" * 68))
    print(c("32;1", "  DONE! djAI (v9.1, based on OpenDJI) is installed!"))
    print(c("32;1", "=" * 68))
    print("  In-goggles usage (no PC required):")
    print("    1. Power on normally (boots 100% into stock DJI O4 with QoL active)")
    print("    2. Hold 5D Stick UP (~0.6 s) to open the djAI Cascade Menu")
    print("       (Analog FPV + DVR, Audio Volume & Sound Packs, Night Tint,")
    print("        OLED Wallpapers, 15 s O4 Cam Cal Auto-Hide, Safe Log Cleaner)")
    print("    3. Or open Status -> Switch Aircraft -> 'Analog FPV'")
    print("    4. Return to DJI O4: select any DJI aircraft or reboot the goggles")
    print()
    print(f"  Stock backup saved to : {backup_dir}")
    print("  Kill switch           : adb shell 'touch /data/local/tmp/odji/DISABLED'")
    print("  Uninstall / Recovery  : run uninstall.sh (or Uninstall_Analog_FPV.command)")
    print()


def run_restore_backup(adb: Adb, explicit_path: str | None, dry_run: bool, assume_yes: bool) -> None:
    """
    Emergency stock restore independent of /vendor/odji/uninstall.sh!
    Checks 4 recovery sources in priority order:
      1. User-specified backup file (--restore-backup PATH) or local backups/*/gps.default.so.stock
      2. On-device /data/local/tmp/odji_backup/gps.default.so.stock
      3. On-device /vendor/odji/gps.default.so.stock or /data/local/tmp/odji_v71_bak/gps.default.so.stock
      4. Bit-exact 18-byte inverse reconstruction directly from /vendor/lib64/gps.default.so
    Always validates restored ELF via live dlopen() + HMI check BEFORE replacing /vendor/lib64/gps.default.so!
    """
    info("Starting emergency stock restore for /vendor/lib64/gps.default.so...")
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    tmp_dir = BACKUPS_DIR / f"restore_tmp_{ts}"
    tmp_dir.mkdir(parents=True, exist_ok=True)
    candidate = tmp_dir / "gps.default.so.stock"
    source_desc = ""

    try:
        if explicit_path:
            p = Path(explicit_path)
            if not p.is_file():
                raise SystemExit(f"ERROR: Specified backup file not found: {p}")
            raw_exp = p.read_bytes()
            if not is_valid_stock_gps(raw_exp):
                raise SystemExit(f"ERROR: Specified file is not a valid stock gps.default.so: {p}")
            candidate.write_bytes(raw_exp)
            source_desc = f"Manual backup ({p})"
        else:
            local_baks = [
                p for p in sorted(BACKUPS_DIR.glob("*/gps.default.so.stock"), reverse=True)
                if "restore_tmp_" not in str(p) and is_valid_stock_gps(p.read_bytes())
            ]
            if local_baks:
                if len(local_baks) > 1 and not assume_yes:
                    print("\n  Found local backups:")
                    for idx, p in enumerate(local_baks[:8], 1):
                        print(f"    [{idx}] {p.parent.name}/gps.default.so.stock (MD5={file_md5(p)})")
                    sel = input("  Choose backup number [1]: ").strip()
                    pick = int(sel) - 1 if sel.isdigit() and 1 <= int(sel) <= len(local_baks[:8]) else 0
                    chosen = local_baks[pick]
                else:
                    chosen = local_baks[0]
                candidate.write_bytes(chosen.read_bytes())
                source_desc = f"Local backup ({chosen})"
            else:
                found = find_existing_stock_backup(adb, tmp_dir / "gps.default.so.probe")
                if found:
                    raw_dev, source_desc = found
                    candidate.write_bytes(raw_dev)

            if not source_desc:
                cur = tmp_dir / "gps.default.so.live"
                adb.pull("/vendor/lib64/gps.default.so", cur)
                raw = cur.read_bytes()
                if is_valid_stock_gps(raw):
                    candidate.write_bytes(raw)
                    source_desc = "Already original stock on device"
                elif raw[:4] == b"\x7fELF" and NEW_NEEDED in raw:
                    idx = raw.index(NEW_NEEDED)
                    inv = bytearray(raw)
                    inv[idx : idx + 18] = OLD_NEEDED
                    candidate.write_bytes(inv)
                    source_desc = f"Bit-exact 18-byte inverse reconstruction (offset 0x{idx:x})"
                else:
                    raise SystemExit("ERROR: Could not find or reconstruct a valid stock gps.default.so!")

        raw_cand = candidate.read_bytes()
        if not is_valid_stock_gps(raw_cand):
            raise SystemExit(f"ERROR: Restored candidate is invalid or still patched ({source_desc})!")

        cand_md5 = file_md5(candidate)
        ok(f"Recovery source : {source_desc}")
        ok(f"Stock gps.default.so validated ({len(raw_cand)} B, MD5={cand_md5}).")

        if dry_run:
            ok("RESTORE DRY-RUN passed — nothing written to /vendor!")
            return

        check_vendor_writable(adb)
        stop_existing_analog_safely(adb)

        # Stage under /data/dji so the dji_services domain can read the stock ELF
        # when it performs the /vendor write (it can't read /data/local/tmp).
        stage = "/data/dji/odji_restore_stage"
        adb.shell(f"mkdir -p /data/dji; rm -rf {stage} && mkdir -p {stage}")
        adb.push(candidate, f"{stage}/gps.default.so.stock")
        adb.push(PAYLOAD_DIR / "test_dlopen_gps", f"{stage}/test_dlopen_gps")
        adb.shell(f"chmod 755 {stage}/test_dlopen_gps")

        info("Verifying restored gps.default.so via live dlopen()...")
        dl_r = adb.shell(f"{stage}/test_dlopen_gps {stage}/gps.default.so.stock", check=False)
        for line in dl_r.stdout.strip().splitlines():
            print(f"    {line}")
        if "id=gps" not in dl_r.stdout or "libodji_boot.so loaded in process: NO" not in dl_r.stdout:
            adb.shell(f"rm -rf {stage}", check=False)
            raise RuntimeError("Pre-flight check on stock gps.default.so failed — aborting safely!")
        ok("Stock ELF check passed (HMI=gps, no boot hook)!")

        info("Restoring stock /vendor/lib64/gps.default.so and removing /vendor/odji...")
        vendor_write(adb, f"""cp {stage}/gps.default.so.stock /vendor/lib64/gps.default.so.restore
chmod 644 /vendor/lib64/gps.default.so.restore
sh -c "chcon u:object_r:vendor_file:s0 /vendor/lib64/gps.default.so.restore || true"
sync
mv -f /vendor/lib64/gps.default.so.restore /vendor/lib64/gps.default.so
rm -rf /vendor/odji /vendor/lib64/libodji_boot.so""", keep_ro=False)
        got_md5 = adb.shell("md5sum /vendor/lib64/gps.default.so").stdout.strip().split()[0]
        if got_md5 != cand_md5:
            raise RuntimeError(f"MD5 mismatch after restore: {got_md5} != {cand_md5}")

        ro_res = adb.shell("mount -o remount,ro /vendor", check=False)
        if ro_res.returncode == 0:
            ok("/vendor remounted read-only (ro).")
        else:
            info("/vendor flushed via sync (will mount ro automatically on reboot).")

        adb.shell(
            f"rm -rf {stage}; rm -f /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-shm.bin /tmp/odji-rf-popup.txt; "
            "touch /data/local/tmp/odji/MANUAL_UI_STOP 2>/dev/null || true; "
            "pkill -x dji_glasses 2>/dev/null || true; sleep 0.5; setprop dji.glasses_service 1",
            check=False,
        )
        ok(f"Emergency restore SUCCEEDED! (/vendor/lib64/gps.default.so MD5={got_md5}, stock UI restored)")
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def _live_gps_is_djai_patched(adb: Adb) -> bool:
    """True only if the live /vendor/lib64/gps.default.so carries djAI's OWN patch
    marker (NEW_NEEDED = /vendor/odji/b.so). A stock library, or a device carrying
    a DIFFERENT analog mod (e.g. AnalG3N, which uses another needed-lib slot),
    returns False -- so djAI never rewrites a /vendor it did not patch."""
    try:
        BACKUPS_DIR.mkdir(parents=True, exist_ok=True)
        probe = BACKUPS_DIR / "uninstall_probe_gps.so"
        adb.pull("/vendor/lib64/gps.default.so", probe)
        raw = probe.read_bytes()
        return len(raw) >= 4 and raw[:4] == b"\x7fELF" and NEW_NEEDED in raw
    except Exception:
        return False


def run_uninstall(adb: Adb, dry_run: bool, assume_yes: bool) -> None:
    info("Starting full uninstall (restoring 100% factory stock /vendor)...")
    if dry_run:
        run_restore_backup(adb, None, dry_run=True, assume_yes=assume_yes)
        return
    has_uninst = adb.shell("[ -x /vendor/odji/uninstall.sh ] && echo YES || echo NO", check=False).stdout.strip()
    # SAFETY GATE: only ever touch /vendor if djAI actually installed on THESE
    # goggles -- its on-device uninstaller is present, OR the live gps.default.so
    # still carries djAI's own patch marker. Otherwise refuse, so running
    # "uninstall" on stock goggles, or on a device carrying a different analog mod
    # (e.g. AnalG3N), never remounts, rewrites, or reconstructs /vendor.
    if has_uninst != "YES" and not _live_gps_is_djai_patched(adb):
        # Marker: the GUI shows a clear "nothing to uninstall" card instead of a
        # misleading success card. Keep this message free of success keywords
        # (stock/restored/uninstall/complete).
        print("[djai-nothing-installed]")
        ok("No permanent djAI install found — nothing to remove; /vendor was not touched.")
        info("A RAM test writes nothing permanent: restart the goggles, or use "
             "'Stop / revert (RAM)'. If a DIFFERENT analog mod is installed, use "
             "ITS own uninstaller.")
        return
    check_vendor_writable(adb)
    if has_uninst == "YES":
        r = adb.shell("/system/bin/sh /vendor/odji/uninstall.sh", check=False, timeout=30)
        print(r.stdout)
        if r.returncode == 0:
            ok("Uninstall complete — /vendor is back to 100% factory stock!")
            return
        warn("On-device uninstall.sh failed — falling back automatically to 4-tier emergency backup restore!")
    run_restore_backup(adb, None, dry_run=False, assume_yes=assume_yes)


def _try_software_reboot(adb: Adb) -> bool:
    """Attempt a software reboot through several paths; return True only if the
    device actually drops off ADB (i.e. the reboot was NOT blocked by SELinux)."""
    for cmd in ("reboot", "svc power reboot", "setprop sys.powerctl reboot"):
        adb.shell(cmd, check=False, timeout=10)
        time.sleep(3)
        alive = adb.shell("echo alive", check=False, timeout=5)
        if alive.returncode != 0 or "alive" not in alive.stdout:
            return True
    return False


def run_recover(adb: Adb) -> None:
    """Recover goggles stuck in 'acm,adb' USB mode with no OTG/DUML interfaces.

    Root cause (see logs): the DUML ADB-enable sets sys.usb.config=acm,adb, which
    drops the DJI OTG/bulk/DUML interfaces — so the dji_services RCE pipe (MI4)
    disappears AND the goggles' own OTG / Wired Connection menu entry is gone,
    which in turn blocks the /vendor write path and leaves the user unable to flip
    USB modes from the UI. On Android 9 Enforcing, u:r:su:s0 cannot set sys.powerctl
    (reboot) or sys.usb.config, so the only reliable reset is a PHYSICAL power cycle.
    This makes that power cycle land on a clean 100% stock boot and tells the user
    exactly what to do. Needs only adb (no DUML/MI4), so it works in the stuck state.
    """
    info("OpenDJI recovery: returning the goggles to a clean stock state...")

    # 1. Kill switch: next boot stays 100% stock (the hook loads, reads the flag, exits).
    adb.shell("mkdir -p /data/local/tmp/odji && touch /data/local/tmp/odji/DISABLED", check=False)
    ok("Kill switch set (/data/local/tmp/odji/DISABLED) — OpenDJI stays bypassed on next boot.")

    # 2. Revert RF to stock digital, then stop any modded/duplicate dji_glasses and
    #    bring a single stock UI back up via init.
    stop_existing_analog_safely(adb)
    info("Stopping any modded/duplicate dji_glasses and restoring the stock UI...")
    adb.shell(
        "touch /data/local/tmp/odji/MANUAL_UI_STOP 2>/dev/null || true; "
        "setprop dji.glasses_service 0; sleep 1; "
        "pkill -x dji_glasses 2>/dev/null || true; sleep 1; "
        "rm -f /data/local/tmp/odji/MANUAL_UI_STOP; "
        "setprop dji.glasses_service 1",
        check=False, timeout=25,
    )
    ok("Stock UI service restarted (single instance).")

    # 3. Try to restore the stock USB gadget config directly (usually SELinux-blocked).
    STOCK_USB = "rndis,mass_storage,bulk,acm"  # DJI OTG/DUML interface set
    before = adb.shell("getprop sys.usb.config", check=False).stdout.strip()
    info(f"USB gadget config is '{before or '?'}'; trying to restore '{STOCK_USB}'...")
    adb.shell(f"setprop sys.usb.config {STOCK_USB}", check=False)
    time.sleep(2)
    after = adb.shell("getprop sys.usb.config", check=False).stdout.strip()
    if after == STOCK_USB:
        ok(f"USB gadget config restored to stock ({after}) — OTG/DUML interfaces should be back!")
        info("Reconnect USB-C, then verify with: python3 tools/root/vendor_push.py --probe")
        return

    # 4. Try a software reboot (works only if the firmware lets su set sys.powerctl).
    info("USB reconfig blocked by SELinux (expected); attempting a software reboot...")
    if _try_software_reboot(adb):
        ok("Reboot accepted — the goggles are restarting into stock USB/OTG mode.")
        return

    # 5. All software paths blocked: a physical power cycle is the only reset.
    warn("Software reboot AND USB reconfig are both blocked by SELinux Enforcing (u:r:su:s0).")
    print()
    print(c("33;1", "  ACTION REQUIRED — physically power-cycle the goggles:"))
    print("    1. Press the power button once, then press & hold until they power OFF")
    print("       (or unplug power). Wait ~3 seconds.")
    print("    2. Power them back on.")
    print()
    print("  Why a power cycle: the DUML ADB-enable left USB in 'acm,adb' mode, which")
    print("  removed the DJI OTG/DUML interfaces. SELinux blocks su from setting")
    print("  sys.powerctl / sys.usb.config, so only a power cycle resets the USB gadget.")
    print("  The kill switch is set, so the goggles boot 100% stock and the OTG / Wired")
    print("  Connection menu entry returns.")
    print()
    print("  After the power cycle, reconnect USB-C and verify the RCE pipe is back:")
    print("    python3 tools/root/vendor_push.py --probe        (expect: blackbox RCE alive)")
    print("  then re-run the installer with --uninstall or --reinstall.")


def run_recovery_menu(adb: Adb, hashes: dict[str, str], dry_run: bool, skip_fw_check: bool, assume_yes: bool) -> None:
    print(c("36;1", "  Maintenance & Recovery Menu:"))
    print("    [1] Uninstall        — Remove completely & restore 100% stock /vendor")
    print("    [2] Reinstall/Repair — Cleanly reinstall v9.1 (repairs files, SELinux, crash guard)")
    print("    [3] Backup Restore   — Emergency stock restore from backup (or 18-byte inverse)")
    print("    [4] Show Status      — Read-only device, firmware & RF status check")
    print("    [5] Recover          — Unstick USB/OTG mode & restore stock (power-cycle guide)")
    print("    [0] Cancel")
    print()
    choice = input("  Select [1/2/3/4/5/0]: ").strip()
    print()
    if choice == "1":
        run_uninstall(adb, dry_run, assume_yes)
    elif choice == "2":
        run_install(adb, hashes, dry_run, skip_fw_check, assume_yes, force_reinstall=True)
    elif choice == "3":
        run_restore_backup(adb, None, dry_run, assume_yes)
    elif choice == "4":
        run_status(adb)
    elif choice == "5":
        run_recover(adb)
    else:
        info("Cancelled — no changes were made.")


def run_status(adb: Adb) -> None:
    info("Current DJI Goggles 3 status:")
    print(adb.shell(
        "echo \"Device  : $(getprop ro.product.device)\"; "
        "echo \"Firmware: $(getprop ro.dji.build.version) (inc $(getprop ro.build.version.incremental))\"; "
        "echo \"RF-State: $(/vendor/odji/s2_rf_switch.sh status 2>/dev/null || echo 'not installed')\"; "
        "echo \"/vendor : $(mount | grep ' /vendor ')\"; "
        "echo \"Hook    : $(ls -la /vendor/odji/b.so 2>/dev/null || echo 'not installed')\"; "
        "echo \"Procs   :\"; ps -AZ | grep -E 's2_sdr_daemon|dji_glasses' | grep -v grep || true; "
        "echo \"Frames  : $(cat /data/local/tmp/odji/frames 2>/dev/null || echo '-')\"",
        check=False,
    ).stdout)


def main() -> int:
    ap = argparse.ArgumentParser(description="djAI Permanent Analog FPV & QoL Installer (v9.1)")
    ap.add_argument("--dry-run", action="store_true", help="Verify device & create backup only, write nothing to /vendor")
    ap.add_argument("--uninstall", action="store_true", help="Remove /vendor/odji and restore stock /vendor")
    ap.add_argument("--reinstall", action="store_true", help="Cleanly reinstall / repair v9.1 (files, SELinux, crash guard)")
    ap.add_argument("--restore-backup", nargs="?", const="", default=None, metavar="PATH",
                    help="Emergency restore of stock gps.default.so from backup (or 18-byte inverse)")
    ap.add_argument("--menu", action="store_true", help="Interactive menu (Uninstall / Reinstall / Backup Restore / Status / Recover)")
    ap.add_argument("--status", action="store_true", help="Show current installation and RF status")
    ap.add_argument("--recover", action="store_true",
                    help="Unstick goggles left in acm,adb USB mode (no OTG/DUML): set kill switch, "
                         "stop modded UI, restore stock USB/reboot, else guide a physical power cycle")
    ap.add_argument("--yes", action="store_true", help="Non-interactive mode (no prompts)")
    ap.add_argument("--skip-fw-check", action="store_true", help="Skip firmware version guard (at your own risk)")
    ap.add_argument("--serial", default=None, help="Target a specific ADB serial number")
    ap.add_argument("--selftest", action="store_true", help="Offline selftest (DUML CRC + payload integrity, no goggles needed)")
    args = ap.parse_args()

    banner()
    duml_selftest()
    hashes = verify_local_payload()

    if args.selftest:
        ok("DUML CRC vector & payload selftest passed!")
        return 0

    adb_bin = find_adb()
    if not adb_bin:
        fail("Android 'adb' was not found!")
        if platform.system() == "Darwin":
            print("    macOS install: brew install android-platform-tools")
        elif platform.system() == "Linux":
            print("    Linux install: sudo apt install android-tools-adb")
        else:
            print("    Windows: download Android Platform-Tools and place in PATH or ./platform-tools/.")
        return 1
    ok(f"ADB found: {adb_bin}")

    adb = wait_for_goggles_adb_root(adb_bin, args.serial, args.skip_fw_check, args.yes)

    if args.status:
        run_status(adb)
        return 0
    if args.recover:
        run_recover(adb)
        return 0
    if args.menu:
        run_recovery_menu(adb, hashes, args.dry_run, args.skip_fw_check, args.yes)
        return 0
    if args.restore_backup is not None:
        run_restore_backup(adb, args.restore_backup or None, args.dry_run, args.yes)
        return 0
    if args.uninstall:
        run_uninstall(adb, args.dry_run, args.yes)
        return 0
    if args.reinstall:
        run_install(adb, hashes, args.dry_run, args.skip_fw_check, args.yes, force_reinstall=True)
        return 0

    run_install(adb, hashes, args.dry_run, args.skip_fw_check, args.yes, force_reinstall=False)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\nCancelled.")
        sys.exit(130)
    except Exception as exc:
        fail(str(exc))
        sys.exit(1)
