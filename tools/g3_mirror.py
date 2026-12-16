#!/usr/bin/env python3
"""
AnalG3N Live Screen Mirror & MP4 Recorder for DJI Goggles 3 & N3 (based on OpenDJI).
https://codeberg.org/yi5/AnalG3N

Connects over USB (ADB port forward) to mod_display_hook.so's opt-in 127.0.0.1:5900
AG3N MJPEG stream:
  - Automatically keeps the Goggles 3 OLED displays AWAKE while connected (even
    when sitting on your desk off-head) and restores normal proximity auto-sleep
    the moment you disconnect.
  - Displays live 1080p/540p video in a native GPU-accelerated ffplay (SDL2/Metal)
    window (avoiding Apple's deprecated Tk 8.5 blank-canvas bug on modern macOS).
  - Also serves a sleek local Web Dashboard + MJPEG stream on http://127.0.0.1:8765
    (clickable REC/SNAP/HUD buttons + direct OBS Browser/Media Source stream!).
  - Records steady-framerate 1080p H.264 MP4 videos (+ optional synchronized mic
    audio for hardware buzzer sound packs) and lossless PNG screenshots.

Usage:
  ./tools/g3_mirror.py                        # Native ffplay window + web UI
  ./tools/g3_mirror.py --debug                # Start with live debug HUD on
  ./tools/g3_mirror.py --record demo.mp4      # Start recording MP4 immediately
  ./tools/g3_mirror.py --audio                # Also record mic audio (buzzer tones!)
  ./tools/g3_mirror.py --half --fps 60        # Fast 960x540 @ 60 fps mode
  ./tools/g3_mirror.py --web                  # Open in browser instead of ffplay
  ./tools/g3_mirror.py --headless --record a.mp4 --duration 15
  ./tools/g3_mirror.py --selftest             # Offline end-to-end verification

Live Controls (terminal hotkeys OR Web Dashboard at http://127.0.0.1:8765):
  R : Start / Stop H.264 MP4 recording
  S : Save 1080p PNG screenshot
  D : Toggle Debug Telemetry HUD (FPS, Push Hz, Encode ms, Bitrate, OLED state)
  M : Switch 1080p <-> 540p live
  O : Open Web Control Panel in browser
  Q : Quit cleanly (finalizes active MP4 & restores goggles proximity auto-sleep)

License: MIT. Original code for AnalG3N (based on OpenDJI).
"""
from __future__ import annotations

import argparse
import collections
import io
import json
import os
import platform
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import webbrowser
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

MIRROR_MAGIC = 0x4E334741  # "AG3N" little-endian
REQ_FMT = "<IHHHH"         # magic, flags, max_fps, quality, reserved (12 B)
HDR_FMT = "<IIIIIIII"      # magic, seq, w, h, jpeg_len, encode_us, push_count, flags (32 B)
HDR_SIZE = struct.calcsize(HDR_FMT)

FLAG_LIVE_PUSH  = 1 << 0
FLAG_HEARTBEAT  = 1 << 1
FLAG_ANALOG     = 1 << 2
FLAG_KEEP_AWAKE = 1 << 3

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CAPTURES_DIR = REPO_ROOT / "captures"


# ---- ADB helpers -----------------------------------------------------------

def adb_base(adb_bin: str, serial: str | None) -> list[str]:
    cmd = [adb_bin]
    if serial:
        cmd += ["-s", serial]
    return cmd


def setup_adb_forward(adb_bin: str, serial: str | None, local_port: int,
                      remote_port: int = 5900) -> tuple[bool, str]:
    try:
        r = subprocess.run(
            adb_base(adb_bin, serial) + ["devices"],
            capture_output=True, text=True, timeout=8,
        )
    except Exception as exc:
        return False, f"adb failed: {exc}"

    if r.returncode != 0:
        return False, (r.stderr or r.stdout).strip() or "adb devices failed"
    devs = [
        ln.split()[0]
        for ln in r.stdout.splitlines()[1:]
        if len(ln.split()) >= 2 and ln.split()[1] == "device"
    ]
    if not devs:
        return False, "no ADB device detected (plug in Goggles 3 USB-C & run AnalG3N)"

    if serial and serial not in devs:
        return False, "selected ADB device is not online"
    if not serial and len(devs) > 1:
        return False, "multiple ADB devices online; unplug the others or pass --serial"
    target_serial = serial or devs[0]
    try:
        rf = subprocess.run(
            adb_base(adb_bin, target_serial) + ["forward", f"tcp:{local_port}", f"tcp:{remote_port}"],
            capture_output=True, text=True, timeout=8,
        )
        if rf.returncode != 0:
            return False, (rf.stderr or rf.stdout).strip() or "adb forward failed"
        return True, target_serial
    except Exception as exc:
        return False, f"adb forward error: {exc}"


def remove_adb_forward(adb_bin: str, serial: str | None, local_port: int) -> None:
    try:
        subprocess.run(
            adb_base(adb_bin, serial) + ["forward", "--remove", f"tcp:{local_port}"],
            capture_output=True, text=True, timeout=5,
        )
    except Exception:
        pass


# ---- Telemetry / Debug HUD overlay -----------------------------------------

class StreamStats:
    """Rolling real-time stream & goggles telemetry."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.ts_win: collections.deque[tuple[float, int, int]] = collections.deque(maxlen=90)
        self.connected = False
        self.status_msg = "Connecting to Goggles 3..."
        self.width = 1920
        self.height = 1080
        self.seq = 0
        self.dropped = 0
        self.last_seq = 0
        self.jpeg_bytes = 0
        self.encode_ms = 0.0
        self.flags = 0
        self.stream_fps = 0.0
        self.push_fps = 0.0
        self.mbps = 0.0
        self.total_frames = 0

    def set_status(self, connected: bool, msg: str) -> None:
        with self._lock:
            self.connected = connected
            self.status_msg = msg
            if not connected:
                self.ts_win.clear()
                self.stream_fps = 0.0
                self.push_fps = 0.0
                self.mbps = 0.0
                self.last_seq = 0

    def record_frame(self, seq: int, w: int, h: int, jlen: int, encode_us: int,
                     push_count: int, flags: int) -> None:
        now = time.monotonic()
        with self._lock:
            self.connected = True
            self.status_msg = "LIVE"
            self.width = w
            self.height = h
            if self.last_seq > 0 and seq > self.last_seq + 1:
                self.dropped += (seq - self.last_seq - 1)
            self.last_seq = seq
            self.seq = seq
            self.jpeg_bytes = jlen
            self.encode_ms = encode_us / 1000.0
            self.flags = flags
            self.total_frames += 1
            self.ts_win.append((now, jlen, push_count))

            while len(self.ts_win) > 2 and (now - self.ts_win[0][0]) > 1.5:
                self.ts_win.popleft()

            if len(self.ts_win) >= 2:
                dt = self.ts_win[-1][0] - self.ts_win[0][0]
                if dt > 0.05:
                    n_frames = len(self.ts_win) - 1
                    total_b = sum(x[1] for x in list(self.ts_win)[1:])
                    d_push = (self.ts_win[-1][2] - self.ts_win[0][2]) & 0xFFFFFFFF
                    self.stream_fps = n_frames / dt
                    self.push_fps = d_push / dt
                    self.mbps = (total_b * 8.0) / (dt * 1_000_000.0)

    def snapshot(self) -> dict:
        with self._lock:
            return {
                "connected": self.connected,
                "status_msg": self.status_msg,
                "width": self.width,
                "height": self.height,
                "seq": self.seq,
                "dropped": self.dropped,
                "jpeg_kb": round(self.jpeg_bytes / 1024.0, 1),
                "encode_ms": round(self.encode_ms, 1),
                "flags": self.flags,
                "stream_fps": round(self.stream_fps, 1),
                "push_fps": round(self.push_fps, 1),
                "mbps": round(self.mbps, 1),
                "total_frames": self.total_frames,
                "keep_awake": bool(self.flags & FLAG_KEEP_AWAKE),
                "analog": bool(self.flags & FLAG_ANALOG),
            }


_FONT_CACHE: dict[int, object] = {}


def _load_mono_font(size: int):
    f = _FONT_CACHE.get(size)
    if f is not None:
        return f
    for candidate in (
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Menlo.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "C:/Windows/Fonts/consola.ttf",
    ):
        if os.path.exists(candidate):
            try:
                f = ImageFont.truetype(candidate, size)
                _FONT_CACHE[size] = f
                return f
            except Exception:
                pass
    f = ImageFont.load_default()
    _FONT_CACHE[size] = f
    return f


def draw_debug_hud(img: Image.Image, st: dict, target_fps: int,
                   rec_info: tuple[bool, float, int]) -> Image.Image:
    """Draw a sleek translucent AnalG3N debug telemetry HUD on top-left of img."""
    base = img.convert("RGBA")
    overlay = Image.new("RGBA", base.size, (0, 0, 0, 0))
    draw = ImageDraw.Draw(overlay)

    w, _h = base.size
    scale = max(0.60, w / 1280.0)
    f_hdr = _load_mono_font(max(12, int(14 * scale)))
    f_row = _load_mono_font(max(11, int(13 * scale)))

    pad = int(14 * scale)
    bx, by = int(18 * scale), int(18 * scale)
    bw = int(360 * scale)
    line_h = int(20 * scale)

    is_analog = bool(st["flags"] & FLAG_ANALOG)
    is_live = bool(st["flags"] & FLAG_LIVE_PUSH)
    is_awake = bool(st["flags"] & FLAG_KEEP_AWAKE)
    rec_on, rec_sec, rec_bytes = rec_info

    rows = [
        ("STREAM FPS", f"{st['stream_fps']:5.1f} fps  (cap {target_fps})", (0, 224, 210, 255)),
        ("G3 PUSH HZ", f"{st['push_fps']:5.1f} Hz   ({'LIVE' if is_live else 'IDLE'})", (230, 238, 245, 255)),
        ("G3 ENCODE",  f"{st['encode_ms']:5.1f} ms   ({st['jpeg_kb']:.0f} KB/f)", (230, 238, 245, 255)),
        ("USB LINK",   f"{st['mbps']:5.1f} Mbps  ({st['width']}x{st['height']})", (230, 238, 245, 255)),
        ("RF MODE",    "ANALOG FPV 5.8G" if is_analog else "DJI O4 DIGITAL UI",
         (255, 176, 46, 255) if is_analog else (120, 215, 255, 255)),
        ("OLED AWAKE", "LOCKED ON (MIRROR)" if is_awake else "PROXIMITY SENSOR",
         (82, 235, 160, 255) if is_awake else (165, 180, 195, 255)),
        ("FRAMES",     f"#{st['seq']}  (drop {st['dropped']})", (165, 180, 195, 255)),
    ]
    if rec_on:
        mm, ss = divmod(rec_sec, 60.0)
        mb = rec_bytes / (1024.0 * 1024.0)
        rows.append(("RECORDING", f"● {int(mm):02d}:{ss:04.1f}  ({mb:.1f} MB)", (255, 85, 85, 255)))

    bh = pad * 2 + int(24 * scale) + len(rows) * line_h + int(6 * scale)

    draw.rounded_rectangle(
        [bx, by, bx + bw, by + bh],
        radius=int(10 * scale),
        fill=(10, 14, 18, 196),
        outline=(0, 209, 193, 145),
        width=1,
    )
    draw.text((bx + pad, by + pad - int(2 * scale)), "AnalG3N LIVE TELEMETRY",
              font=f_hdr, fill=(0, 224, 210, 255))
    sep_y = by + pad + int(20 * scale)
    draw.line([(bx + pad, sep_y), (bx + bw - pad, sep_y)], fill=(255, 255, 255, 36), width=1)

    ry = sep_y + int(8 * scale)
    val_x = bx + int(122 * scale)
    for k, v, col in rows:
        draw.text((bx + pad, ry), k, font=f_row, fill=(145, 162, 178, 255))
        draw.text((val_x, ry), v, font=f_row, fill=col)
        ry += line_h

    return Image.alpha_composite(base, overlay).convert("RGB")


def composite_hud_jpeg(raw_jpeg: bytes, st: dict, target_fps: int,
                       rec_info: tuple[bool, float, int]) -> bytes:
    im = Image.open(io.BytesIO(raw_jpeg))
    hud = draw_debug_hud(im, st, target_fps, rec_info)
    out = io.BytesIO()
    hud.save(out, format="JPEG", quality=88)
    return out.getvalue()


# ---- Steady-Clock H.264 MP4 Recorder (+ optional Mac mic audio) ------------

class Mp4Recorder:
    """Writes constant-framerate H.264 MP4 via ffmpeg at exact real-time cadence."""

    def __init__(self, ffmpeg_bin: str, out_path: Path, fps: int,
                 audio_device: str | None = None, burn_debug: bool = False) -> None:
        self.ffmpeg_bin = ffmpeg_bin
        self.out_path = out_path
        self.fps = max(1, min(60, fps))
        self.audio_device = audio_device
        self.burn_debug = burn_debug

        self._lock = threading.Lock()
        self._latest_jpeg: bytes | None = None
        self._stop_evt = threading.Event()
        self._thread: threading.Thread | None = None
        self._vproc: subprocess.Popen | None = None
        self._aproc: subprocess.Popen | None = None
        self._tmp_video: Path | None = None
        self._tmp_audio: Path | None = None
        self.start_ts = 0.0
        self.frames_written = 0
        self.active = False

    def start(self, initial_jpeg: bytes | None = None) -> None:
        self.out_path.parent.mkdir(parents=True, exist_ok=True)
        with self._lock:
            self._latest_jpeg = initial_jpeg

        if self.audio_device is not None:
            self._tmp_video = self.out_path.with_suffix(".video_tmp.mp4")
            self._tmp_audio = self.out_path.with_suffix(".audio_tmp.m4a")
            v_target = self._tmp_video
        else:
            v_target = self.out_path

        vcmd = [
            self.ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
            "-f", "image2pipe", "-vcodec", "mjpeg", "-framerate", str(self.fps), "-i", "pipe:0",
            "-c:v", "libx264", "-preset", "veryfast", "-crf", "17",
            "-pix_fmt", "yuv420p", "-movflags", "+faststart",
            str(v_target),
        ]
        self._vproc = subprocess.Popen(
            vcmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
        )

        if self.audio_device is not None and self._tmp_audio is not None:
            sys_name = platform.system()
            if sys_name == "Darwin":
                ain = ["-f", "avfoundation", "-i", f":{self.audio_device}"]
            elif sys_name == "Linux":
                ain = ["-f", "pulse", "-i", self.audio_device]
            else:
                ain = ["-f", "dshow", "-i", f"audio={self.audio_device}"]
            acmd = [
                self.ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                *ain, "-c:a", "aac", "-b:a", "192k", str(self._tmp_audio),
            ]
            try:
                self._aproc = subprocess.Popen(
                    acmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                )
            except Exception:
                self._aproc = None

        self.start_ts = time.monotonic()
        self.frames_written = 0
        self.active = True
        self._stop_evt.clear()
        self._thread = threading.Thread(target=self._feeder, daemon=True)
        self._thread.start()

    def push_jpeg(self, jpeg_bytes: bytes) -> None:
        with self._lock:
            self._latest_jpeg = jpeg_bytes

    def _feeder(self) -> None:
        interval = 1.0 / float(self.fps)
        next_t = time.monotonic()
        while not self._stop_evt.is_set():
            with self._lock:
                frame = self._latest_jpeg
            if frame is not None and self._vproc and self._vproc.stdin:
                try:
                    self._vproc.stdin.write(frame)
                    self.frames_written += 1
                except BrokenPipeError:
                    break
                except Exception:
                    break
            next_t += interval
            sleep_s = next_t - time.monotonic()
            if sleep_s > 0:
                self._stop_evt.wait(sleep_s)
            elif sleep_s < -0.5:
                next_t = time.monotonic()

    def info(self) -> tuple[bool, float, int]:
        if not self.active:
            return False, 0.0, 0
        dur = max(0.0, time.monotonic() - self.start_ts)
        target = self._tmp_video if self._tmp_video else self.out_path
        try:
            sz = target.stat().st_size if target.exists() else 0
        except Exception:
            sz = 0
        return True, dur, sz

    def stop(self) -> tuple[bool, Path, str]:
        if not self.active:
            return False, self.out_path, "not recording"
        self.active = False
        self._stop_evt.set()
        if self._thread:
            self._thread.join(timeout=3.0)

        verr = ""
        if self._vproc:
            try:
                if self._vproc.stdin:
                    self._vproc.stdin.flush()
                    self._vproc.stdin.close()
                    self._vproc.stdin = None
            except Exception:
                self._vproc.stdin = None
            try:
                _, err_b = self._vproc.communicate(timeout=15.0)
                verr = err_b.decode("utf-8", "replace").strip()
            except Exception:
                self._vproc.kill()

        if self._aproc:
            try:
                if self._aproc.stdin:
                    self._aproc.stdin.write(b"q\n")
                    self._aproc.stdin.flush()
                    self._aproc.stdin.close()
                    self._aproc.stdin = None
            except Exception:
                self._aproc.stdin = None
            try:
                self._aproc.wait(timeout=8.0)
            except Exception:
                self._aproc.terminate()
                try:
                    self._aproc.wait(timeout=3.0)
                except Exception:
                    self._aproc.kill()

        if self._tmp_video and self._tmp_audio:
            if self._tmp_video.exists() and self._tmp_audio.exists() and self._tmp_audio.stat().st_size > 1024:
                mux = subprocess.run([
                    self.ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                    "-i", str(self._tmp_video), "-i", str(self._tmp_audio),
                    "-c", "copy", "-shortest", "-movflags", "+faststart",
                    str(self.out_path),
                ], capture_output=True, text=True, timeout=30)
                self._tmp_video.unlink(missing_ok=True)
                self._tmp_audio.unlink(missing_ok=True)
                if mux.returncode != 0:
                    return False, self.out_path, mux.stderr.strip() or "audio mux failed"
            elif self._tmp_video.exists():
                self._tmp_video.replace(self.out_path)
                self._tmp_audio.unlink(missing_ok=True)

        ok = self.out_path.exists() and self.out_path.stat().st_size > 0
        return ok, self.out_path, verr


# ---- Native GPU Preview Window via ffplay (SDL2 + Metal) -------------------

class FfplayViewer:
    """Zero-lag GPU-accelerated live window using ffplay (works cleanly on all macOS versions)."""

    def __init__(self, ffplay_bin: str, width: int = 1280, height: int = 720,
                 title: str = "AnalG3N Live Mirror — DJI Goggles 3") -> None:
        self.ffplay_bin = ffplay_bin
        self.win_w = width
        self.win_h = height
        self.title = title

        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._pending: bytes | None = None
        self._pending_res: tuple[int, int] = (0, 0)
        self._proc: subprocess.Popen | None = None
        self._proc_res: tuple[int, int] = (0, 0)
        self._stop = False
        self.user_closed = False
        self._thread = threading.Thread(target=self._worker, daemon=True)
        self._thread.start()

    def push(self, jpeg_bytes: bytes, w: int, h: int) -> None:
        with self._cond:
            self._pending = jpeg_bytes
            self._pending_res = (w, h)
            self._cond.notify()

    def _spawn(self, res: tuple[int, int]) -> None:
        self._kill_proc()
        cmd = [
            self.ffplay_bin, "-hide_banner", "-loglevel", "error",
            "-fflags", "nobuffer", "-flags", "low_delay",
            "-probesize", "32", "-analyzeduration", "0",
            "-framedrop", "-sync", "ext",
            "-f", "image2pipe", "-vcodec", "mjpeg", "-framerate", "60", "-i", "pipe:0",
            "-window_title", self.title,
            "-x", str(self.win_w), "-y", str(self.win_h),
        ]
        self._proc = subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self._proc_res = res

    def _kill_proc(self) -> None:
        p = self._proc
        self._proc = None
        if p is not None:
            try:
                if p.stdin:
                    p.stdin.close()
                    p.stdin = None
            except Exception:
                pass
            try:
                p.terminate()
                p.wait(timeout=2.0)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass

    def _worker(self) -> None:
        while True:
            with self._cond:
                while not self._stop and self._pending is None:
                    self._cond.wait(timeout=0.15)
                    if self._proc is not None and self._proc.poll() is not None:
                        self.user_closed = True
                        self._proc = None
                        return
                if self._stop:
                    break
                frame = self._pending
                res = self._pending_res
                self._pending = None

            if frame is None:
                continue

            if self._proc is None:
                self._spawn(res)
            elif self._proc.poll() is not None:
                self.user_closed = True
                self._proc = None
                return
            elif res != self._proc_res and res[0] > 0:
                self._spawn(res)

            p = self._proc
            if p and p.stdin:
                try:
                    p.stdin.write(frame)
                    p.stdin.flush()
                except BrokenPipeError:
                    self.user_closed = True
                    self._kill_proc()
                    return
                except Exception:
                    pass
        self._kill_proc()

    def stop(self) -> None:
        with self._cond:
            self._stop = True
            self._cond.notify_all()
        self._thread.join(timeout=2.5)
        self._kill_proc()


# ---- TCP AG3N Stream Receiver Thread ---------------------------------------

def _recv_exact(sock: socket.socket, n: int) -> bytes | None:
    buf = bytearray(n)
    mv = memoryview(buf)
    got = 0
    while got < n:
        chunk = sock.recv_into(mv[got:], n - got)
        if chunk <= 0:
            return None
        got += chunk
    return bytes(buf)


class MirrorClient:
    """Background TCP receiver with automatic reconnect & live frame delivery."""

    def __init__(self, host: str, port: int, half_res: bool, fps: int, quality: int,
                 stats: StreamStats, on_frame, adb_bin: str | None = None,
                 serial: str | None = None, use_adb: bool = True) -> None:
        self.host = host
        self.port = port
        self.half_res = half_res
        self.fps = fps
        self.quality = quality
        self.stats = stats
        self.on_frame = on_frame
        self.adb_bin = adb_bin
        self.serial = serial
        self.use_adb = use_adb

        self._stop = threading.Event()
        self._reconnect = threading.Event()
        self._sock: socket.socket | None = None
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def reconfigure(self, half_res: bool | None = None, fps: int | None = None,
                    quality: int | None = None) -> None:
        if half_res is not None:
            self.half_res = half_res
        if fps is not None:
            self.fps = fps
        if quality is not None:
            self.quality = quality
        self._reconnect.set()
        s = self._sock
        if s:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except Exception:
                pass

    def stop(self) -> None:
        self._stop.set()
        s = self._sock
        if s:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except Exception:
                pass
            try:
                s.close()
            except Exception:
                pass
        self._thread.join(timeout=2.5)

    def _run(self) -> None:
        # Keep setup and cleanup on the worker: stop() may time out while
        # adb is still starting, or setup may never have succeeded at all.
        self._forwarded = False
        try:
            self._receive_loop()
        finally:
            if self._forwarded:
                remove_adb_forward(self.adb_bin, self.serial, self.port)

    def _receive_loop(self) -> None:
        while not self._stop.is_set():
            self._reconnect.clear()
            if self.use_adb and self.adb_bin:
                ok, info = setup_adb_forward(self.adb_bin, self.serial, self.port, 5900)
                if not ok:
                    self.stats.set_status(False, f"Waiting for ADB: {info}")
                    self._stop.wait(1.2)
                    continue
                self.serial = info
                self._forwarded = True
                if self._stop.is_set():
                    break

            self.stats.set_status(False, f"Connecting to {self.host}:{self.port}...")
            sock = None
            try:
                sock = socket.create_connection((self.host, self.port), timeout=2.5)
                sock.settimeout(4.0)
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self._sock = sock

                flags = 1 if self.half_res else 0
                req = struct.pack(REQ_FMT, MIRROR_MAGIC, flags, self.fps, self.quality, 0)
                sock.sendall(req)

                while not self._stop.is_set() and not self._reconnect.is_set():
                    raw_hdr = _recv_exact(sock, HDR_SIZE)
                    if not raw_hdr:
                        break
                    magic, seq, w, h, jlen, enc_us, pushes, fflags = struct.unpack(HDR_FMT, raw_hdr)
                    if magic != MIRROR_MAGIC or jlen == 0 or jlen > 4 * 1024 * 1024:
                        break
                    jpeg = _recv_exact(sock, jlen)
                    if not jpeg:
                        break
                    self.stats.record_frame(seq, w, h, jlen, enc_us, pushes, fflags)
                    self.on_frame(jpeg, w, h)
            except Exception as exc:
                if not self._stop.is_set() and not self._reconnect.is_set():
                    self.stats.set_status(False, f"Reconnecting ({type(exc).__name__})...")
            finally:
                self._sock = None
                if sock:
                    try:
                        sock.close()
                    except Exception:
                        pass
            if not self._stop.is_set() and not self._reconnect.is_set():
                self._stop.wait(0.8)


# ---- Built-In Local Web Dashboard + OBS MJPEG Stream -----------------------

WEB_HTML = """<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<title>AnalG3N Live Mirror — DJI Goggles 3</title>
<style>
  :root { --bg:#080c10; --panel:#10171f; --accent:#00d1c1; --rec:#ff4d4d; --txt:#e8f0f7; --dim:#7b8ea3; }
  * { box-sizing:border-box; margin:0; padding:0; }
  body { background:var(--bg); color:var(--txt); font-family:ui-monospace,SFMono-Regular,Menlo,monospace;
         display:flex; flex-direction:column; height:100vh; overflow:hidden; }
  header { display:flex; align-items:center; justify-content:space-between; gap:12px;
           padding:8px 14px; background:var(--panel); border-bottom:1px solid rgba(255,255,255,.08); }
  .left { display:flex; align-items:center; gap:12px; font-size:13px; }
  .dot { width:9px; height:9px; border-radius:50%; background:#f5b041; display:inline-block; }
  .dot.live { background:var(--accent); box-shadow:0 0 8px var(--accent); }
  .btns { display:flex; gap:8px; align-items:center; }
  button { background:#1a2430; color:var(--txt); border:1px solid rgba(255,255,255,.12);
           border-radius:6px; padding:6px 12px; font:600 12px inherit; cursor:pointer; }
  button:hover { background:#233242; }
  button.on { background:#006b66; border-color:var(--accent); }
  button.rec { background:#a81f1f; border-color:var(--rec); }
  main { flex:1; display:flex; align-items:center; justify-content:center; background:#040608; position:relative; }
  img#feed { max-width:100%; max-height:100%; object-fit:contain; display:block; }
  .rec-tag { color:var(--rec); font-weight:700; font-size:12px; }
  .toast { position:fixed; bottom:16px; left:50%; transform:translateX(-50%);
           background:rgba(16,23,31,.92); border:1px solid var(--accent); border-radius:8px;
           padding:8px 14px; font-size:12px; display:none; }
</style></head><body>
<header>
  <div class="left">
    <span id="dot" class="dot"></span>
    <span id="status">Connecting...</span>
    <span id="recTag" class="rec-tag"></span>
  </div>
  <div class="btns">
    <button id="bRec" onclick="cmd('rec')">● REC (R)</button>
    <button onclick="cmd('snap')">SNAP PNG (S)</button>
    <button id="bHud" onclick="cmd('hud')">HUD (D)</button>
    <button id="bRes" onclick="cmd('res')">1080P</button>
    <button onclick="document.documentElement.requestFullscreen()">FULLSCREEN</button>
  </div>
</header>
<main><img id="feed" src="/stream.mjpg" alt="AnalG3N Live Feed"></main>
<div id="toast" class="toast"></div>
<script>
async function cmd(c){
  const r = await fetch('/api/cmd?c='+c, {method:'POST'});
  const j = await r.json();
  if(j.msg){ const t=document.getElementById('toast'); t.textContent=j.msg; t.style.display='block';
             setTimeout(()=>t.style.display='none', 2600); }
  poll();
}
async function poll(){
  try {
    const r = await fetch('/api/status'); const s = await r.json();
    const dot = document.getElementById('dot');
    dot.className = s.connected ? 'dot live' : 'dot';
    document.getElementById('status').textContent = s.connected
      ? `LIVE ${s.width}x${s.height} • ${s.stream_fps} fps • enc ${s.encode_ms} ms • ${s.mbps} Mbps • ${s.keep_awake ? 'OLED AWAKE' : 'PROX'}`
      : s.status_msg;
    const bRec = document.getElementById('bRec');
    bRec.textContent = s.recording ? '■ STOP REC (R)' : '● REC (R)';
    bRec.className = s.recording ? 'rec' : '';
    document.getElementById('recTag').textContent = s.recording
      ? `● REC ${s.rec_time} (${s.rec_mb} MB)` : '';
    const bHud = document.getElementById('bHud');
    bHud.textContent = s.show_debug ? 'HUD: ON (D)' : 'HUD: OFF (D)';
    bHud.className = s.show_debug ? 'on' : '';
    document.getElementById('bRes').textContent = s.half_res ? '540P' : '1080P';
  } catch(e){}
}
document.addEventListener('keydown', e => {
  const k = e.key.toLowerCase();
  if(k==='r') cmd('rec'); else if(k==='s') cmd('snap');
  else if(k==='d') cmd('hud'); else if(k==='m') cmd('res');
});
setInterval(poll, 400); poll();
</script></body></html>
"""


class MirrorController:
    """Central session controller shared by ffplay, Web UI, and terminal hotkeys."""

    def __init__(self, args: argparse.Namespace, ffmpeg_bin: str | None,
                 ffplay_bin: str | None, adb_bin: str | None) -> None:
        self.args = args
        self.ffmpeg_bin = ffmpeg_bin
        self.ffplay_bin = ffplay_bin
        self.adb_bin = adb_bin

        self.stats = StreamStats()
        self.show_debug = bool(args.debug)
        self.half_res = bool(args.half)

        self._lock = threading.Lock()
        self._frame_cond = threading.Condition(self._lock)
        self._latest_raw: bytes | None = None
        self._latest_preview: bytes | None = None
        self._latest_res: tuple[int, int] = (1920, 1080)
        self._frame_rev = 0

        self.recorder: Mp4Recorder | None = None
        self.viewer: FfplayViewer | None = None
        self.client: MirrorClient | None = None
        self.httpd: ThreadingHTTPServer | None = None
        self.web_port = args.web_port
        self.stop_evt = threading.Event()
        self.last_msg = ""

    def on_frame(self, raw_jpeg: bytes, w: int, h: int) -> None:
        rec = self.recorder
        rec_info = rec.info() if rec else (False, 0.0, 0)
        st = self.stats.snapshot()

        if self.show_debug:
            try:
                preview_jpeg = composite_hud_jpeg(raw_jpeg, st, self.args.fps, rec_info)
            except Exception:
                preview_jpeg = raw_jpeg
        else:
            preview_jpeg = raw_jpeg

        if rec and rec.active:
            if rec.burn_debug and not self.show_debug:
                try:
                    rec.push_jpeg(composite_hud_jpeg(raw_jpeg, st, self.args.fps, rec_info))
                except Exception:
                    rec.push_jpeg(raw_jpeg)
            elif rec.burn_debug:
                rec.push_jpeg(preview_jpeg)
            else:
                rec.push_jpeg(raw_jpeg)

        with self._frame_cond:
            self._latest_raw = raw_jpeg
            self._latest_preview = preview_jpeg
            self._latest_res = (w, h)
            self._frame_rev += 1
            self._frame_cond.notify_all()

        if self.viewer:
            self.viewer.push(preview_jpeg, w, h)

    def get_status_dict(self) -> dict:
        st = self.stats.snapshot()
        rec_on, rec_sec, rec_b = self.recorder.info() if self.recorder else (False, 0.0, 0)
        mm, ss = divmod(rec_sec, 60.0)
        st["recording"] = rec_on
        st["rec_time"] = f"{int(mm):02d}:{ss:04.1f}"
        st["rec_mb"] = round(rec_b / (1024.0 * 1024.0), 1)
        st["show_debug"] = self.show_debug
        st["half_res"] = self.half_res
        return st

    def wait_next_preview(self, last_rev: int, timeout: float = 0.5) -> tuple[int, bytes | None]:
        with self._frame_cond:
            if self._frame_rev == last_rev and not self.stop_evt.is_set():
                self._frame_cond.wait(timeout=timeout)
            return self._frame_rev, self._latest_preview

    def toggle_debug(self) -> str:
        self.show_debug = not self.show_debug
        msg = f"Debug HUD: {'ON' if self.show_debug else 'OFF'}"
        self.last_msg = msg
        return msg

    def toggle_res(self) -> str:
        self.half_res = not self.half_res
        if self.client:
            self.client.reconfigure(half_res=self.half_res)
        msg = f"Resolution: {'960x540 (fast)' if self.half_res else '1920x1080 (Full HD)'}"
        self.last_msg = msg
        return msg

    def take_snapshot(self) -> str:
        with self._lock:
            raw = self._latest_raw
            prev = self._latest_preview
        src = prev if (self.args.burn_debug and self.show_debug and prev) else raw
        if not src:
            return "No frame received yet"
        DEFAULT_CAPTURES_DIR.mkdir(parents=True, exist_ok=True)
        out = DEFAULT_CAPTURES_DIR / f"AnalG3N_{datetime.now().strftime('%Y%m%d_%H%M%S')}.png"
        im = Image.open(io.BytesIO(src))
        im.save(out, format="PNG")
        msg = f"Saved snapshot: {out}"
        self.last_msg = msg
        return msg

    def start_record(self, out_path: Path | None = None) -> str:
        if not self.ffmpeg_bin:
            return "ffmpeg not found in PATH"
        if self.recorder and self.recorder.active:
            return "Already recording"
        if out_path is None:
            DEFAULT_CAPTURES_DIR.mkdir(parents=True, exist_ok=True)
            out_path = DEFAULT_CAPTURES_DIR / f"AnalG3N_{datetime.now().strftime('%Y%m%d_%H%M%S')}.mp4"
        with self._lock:
            seed = self._latest_raw
        self.recorder = Mp4Recorder(
            ffmpeg_bin=self.ffmpeg_bin,
            out_path=out_path,
            fps=self.args.fps,
            audio_device=self.args.audio,
            burn_debug=bool(self.args.burn_debug),
        )
        self.recorder.start(initial_jpeg=seed)
        msg = f"Recording -> {out_path.name}"
        self.last_msg = msg
        return msg

    def stop_record(self) -> str:
        if not self.recorder or not self.recorder.active:
            return "Not recording"
        ok, path, err = self.recorder.stop()
        if ok:
            mb = path.stat().st_size / (1024.0 * 1024.0)
            msg = f"Saved MP4: {path} ({mb:.2f} MB)"
        else:
            msg = f"Record failed: {err}"
        self.last_msg = msg
        return msg

    def toggle_record(self) -> str:
        if self.recorder and self.recorder.active:
            return self.stop_record()
        return self.start_record()

    def start_web_server(self) -> int | None:
        ctrl = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, _fmt, *_a):
                return

            def do_GET(self):
                if self.path == "/" or self.path.startswith("/?"):
                    body = WEB_HTML.encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "text/html; charset=utf-8")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                elif self.path.startswith("/api/status"):
                    body = json.dumps(ctrl.get_status_dict()).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                elif self.path.startswith("/stream.mjpg"):
                    self.send_response(200)
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
                    self.end_headers()
                    rev = -1
                    try:
                        while not ctrl.stop_evt.is_set():
                            rev, jpg = ctrl.wait_next_preview(rev, timeout=0.5)
                            if not jpg:
                                continue
                            hdr = (
                                b"--frame\r\n"
                                b"Content-Type: image/jpeg\r\n"
                                + f"Content-Length: {len(jpg)}\r\n\r\n".encode("ascii")
                            )
                            self.wfile.write(hdr + jpg + b"\r\n")
                            self.wfile.flush()
                    except Exception:
                        pass
                else:
                    self.send_response(404)
                    self.end_headers()

            def do_POST(self):
                if self.path.startswith("/api/cmd"):
                    c = ""
                    if "c=" in self.path:
                        c = self.path.split("c=", 1)[1].split("&", 1)[0]
                    if c == "rec":
                        msg = ctrl.toggle_record()
                    elif c == "snap":
                        msg = ctrl.take_snapshot()
                    elif c == "hud":
                        msg = ctrl.toggle_debug()
                    elif c == "res":
                        msg = ctrl.toggle_res()
                    else:
                        msg = "unknown command"
                    body = json.dumps({"ok": True, "msg": msg}).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                else:
                    self.send_response(404)
                    self.end_headers()

        try:
            self.httpd = ThreadingHTTPServer(("127.0.0.1", self.web_port), Handler)
            self.httpd.daemon_threads = True
            actual_port = self.httpd.server_address[1]
            threading.Thread(target=self.httpd.serve_forever, daemon=True).start()
            return actual_port
        except Exception:
            return None

    def shutdown(self) -> None:
        self.stop_evt.set()
        with self._frame_cond:
            self._frame_cond.notify_all()
        if self.recorder and self.recorder.active:
            print(f"\n[REC] {self.stop_record()}", flush=True)
        if self.viewer:
            self.viewer.stop()
        if self.client:
            self.client.stop()
        if self.httpd:
            try:
                self.httpd.shutdown()
                self.httpd.server_close()
            except Exception:
                pass


def run_interactive(args: argparse.Namespace, ffmpeg_bin: str | None,
                    ffplay_bin: str | None, adb_bin: str | None) -> int:
    ctrl = MirrorController(args, ffmpeg_bin, ffplay_bin, adb_bin)

    web_port = None
    if not args.no_web:
        web_port = ctrl.start_web_server()

    if not args.headless and not args.web:
        if ffplay_bin:
            ctrl.viewer = FfplayViewer(ffplay_bin)
        elif web_port:
            print("[INFO] ffplay not found — falling back to browser viewer.", flush=True)
            webbrowser.open(f"http://127.0.0.1:{web_port}/")

    ctrl.client = MirrorClient(
        host=args.host,
        port=args.port,
        half_res=ctrl.half_res,
        fps=args.fps,
        quality=args.quality,
        stats=ctrl.stats,
        on_frame=ctrl.on_frame,
        adb_bin=adb_bin,
        serial=args.serial,
        use_adb=not args.no_adb,
    )
    ctrl.client.start()

    if args.web and web_port:
        webbrowser.open(f"http://127.0.0.1:{web_port}/")

    if args.record:
        ctrl.start_record(Path(args.record))

    print("=" * 72)
    print("  AnalG3N Live Mirror & Showcase Recorder — DJI Goggles 3")
    if web_port:
        print(f"  Web Dashboard / OBS MJPEG : http://127.0.0.1:{web_port}/  (stream: /stream.mjpg)")
    if ctrl.viewer:
        print("  Live Window               : Native ffplay GPU window (F = fullscreen)")
    print("  OLED Auto-Awake           : Active while connected (auto-restores on quit)")
    print("  Keys: [R] Rec/Stop MP4  [S] Snap PNG  [D] Debug HUD  [M] 1080p/540p  [O] Web  [Q] Quit")
    print("=" * 72, flush=True)

    # Set stdin to single-key non-blocking cbreak mode when interactive TTY
    old_tty = None
    is_tty = sys.stdin.isatty() and platform.system() != "Windows"
    if is_tty:
        try:
            import termios
            import tty
            old_tty = termios.tcgetattr(sys.stdin.fileno())
            tty.setcbreak(sys.stdin.fileno())
        except Exception:
            old_tty = None

    t_end = (time.monotonic() + args.duration) if (args.headless and args.duration > 0) else None
    last_print = 0.0
    try:
        while not ctrl.stop_evt.is_set():
            if ctrl.viewer and ctrl.viewer.user_closed:
                break
            if t_end is not None and ctrl.stats.total_frames > 0 and time.monotonic() >= t_end:
                break

            if is_tty and old_tty is not None:
                rlist, _, _ = select.select([sys.stdin], [], [], 0.15)
                if rlist:
                    ch = sys.stdin.read(1).lower()
                    if ch == "q":
                        break
                    elif ch == "r":
                        print(f"\n[REC] {ctrl.toggle_record()}", flush=True)
                    elif ch == "s":
                        print(f"\n[SNAP] {ctrl.take_snapshot()}", flush=True)
                    elif ch == "d":
                        print(f"\n[HUD] {ctrl.toggle_debug()}", flush=True)
                    elif ch == "m":
                        print(f"\n[RES] {ctrl.toggle_res()}", flush=True)
                    elif ch == "o" and web_port:
                        webbrowser.open(f"http://127.0.0.1:{web_port}/")
            else:
                time.sleep(0.2)

            now = time.monotonic()
            if now - last_print >= 0.4:
                last_print = now
                s = ctrl.get_status_dict()
                if s["connected"]:
                    rec_s = f" | ● REC {s['rec_time']} ({s['rec_mb']} MB)" if s["recording"] else ""
                    awake = "OLED:ON" if s["keep_awake"] else "PROX"
                    line = (
                        f"\r[LIVE] {s['width']}x{s['height']} | {s['stream_fps']:4.1f} fps | "
                        f"enc {s['encode_ms']:4.1f} ms | {s['mbps']:4.1f} Mbps | {awake} | "
                        f"HUD:{'ON' if s['show_debug'] else 'OFF'}{rec_s}    "
                    )
                else:
                    line = f"\r[WAIT] {s['status_msg']}                              "
                sys.stdout.write(line)
                sys.stdout.flush()
    except KeyboardInterrupt:
        pass
    finally:
        if old_tty is not None:
            try:
                import termios
                termios.tcsetattr(sys.stdin.fileno(), termios.TCSADRAIN, old_tty)
            except Exception:
                pass
        print()
        ctrl.shutdown()
    return 0


# ---- Offline End-to-End Selftest -------------------------------------------

def run_selftest(ffmpeg_bin: str | None) -> int:
    print("[SELFTEST] Spinning up synthetic AG3N mirror server on localhost...")
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(1)
    port = srv.getsockname()[1]

    jpegs: list[bytes] = []
    for idx, col in enumerate([(18, 120, 140), (35, 60, 145)]):
        im = Image.new("RGB", (640, 360), col)
        d = ImageDraw.Draw(im)
        d.rectangle([40, 40, 600, 320], outline=(0, 224, 210), width=3)
        d.text((80, 150), f"AnalG3N SELFTEST FRAME {idx}", fill=(255, 255, 255))
        b = io.BytesIO()
        im.save(b, format="JPEG", quality=85)
        jpegs.append(b.getvalue())

    stop_srv = threading.Event()
    req_seen = []

    def serve() -> None:
        try:
            srv.settimeout(5.0)
            c, _ = srv.accept()
            c.settimeout(2.0)
            raw_req = _recv_exact(c, struct.calcsize(REQ_FMT))
            if raw_req:
                req_seen.append(struct.unpack(REQ_FMT, raw_req))
            seq = 0
            while not stop_srv.is_set() and seq < 45:
                seq += 1
                jpg = jpegs[seq & 1]
                hdr = struct.pack(
                    HDR_FMT, MIRROR_MAGIC, seq, 640, 360, len(jpg),
                    42000, seq * 2, FLAG_LIVE_PUSH | FLAG_KEEP_AWAKE,
                )
                c.sendall(hdr + jpg)
                time.sleep(1.0 / 30.0)
            c.close()
        except Exception:
            pass
        finally:
            srv.close()

    th = threading.Thread(target=serve, daemon=True)
    th.start()

    with tempfile.TemporaryDirectory(prefix="analg3n_mirror_test_") as td:
        mp4 = Path(td) / "selftest.mp4"
        png = Path(td) / "selftest_hud.png"
        ns = argparse.Namespace(
            record=None, debug=True, burn_debug=True, audio=None, fps=30,
            half=False, quality=84, host="127.0.0.1", port=port, serial=None,
            no_adb=True, headless=True, duration=0.0, web=False, no_web=False,
            web_port=0,
        )
        ctrl = MirrorController(ns, ffmpeg_bin, None, None)
        wport = ctrl.start_web_server()
        assert wport is not None and wport > 0, "web server failed to start"

        received = 0
        done_evt = threading.Event()
        orig_on_frame = ctrl.on_frame

        def wrapped_on_frame(jb: bytes, w: int, h: int) -> None:
            nonlocal received
            received += 1
            orig_on_frame(jb, w, h)
            if received == 1:
                if ctrl._latest_preview:
                    Image.open(io.BytesIO(ctrl._latest_preview)).save(png, format="PNG")
                if ffmpeg_bin:
                    ctrl.start_record(mp4)
            if received >= 24:
                done_evt.set()

        ctrl.client = MirrorClient(
            host="127.0.0.1", port=port, half_res=False, fps=30, quality=84,
            stats=ctrl.stats, on_frame=wrapped_on_frame, use_adb=False,
        )
        ctrl.client.start()
        ok_wait = done_evt.wait(timeout=6.0)

        # Verify local Web API /api/status while live
        import urllib.request
        with urllib.request.urlopen(f"http://127.0.0.1:{wport}/api/status", timeout=2) as resp:
            status_json = json.loads(resp.read().decode("utf-8"))
        assert status_json["connected"] and status_json["keep_awake"], status_json

        stop_srv.set()
        if ctrl.recorder and ctrl.recorder.active:
            rec_ok, out_p, err = ctrl.recorder.stop()
            assert rec_ok, f"MP4 record failed: {err}"
            sz = out_p.stat().st_size
            assert sz > 4000, f"MP4 too small ({sz} B)"
            dec = subprocess.run(
                [ffmpeg_bin, "-v", "error", "-i", str(out_p), "-f", "null", "-"],
                capture_output=True, text=True, timeout=10,
            )
            assert dec.returncode == 0 and not dec.stderr.strip(), f"MP4 decode failed: {dec.stderr}"
            print(f"[ OK ] Streamed {received} frames, verified Web API, HUD PNG ({png.stat().st_size} B) "
                  f"and H.264 MP4 ({sz} B)")
        ctrl.shutdown()
        th.join(timeout=2.0)

        assert ok_wait and received >= 20, f"expected >=20 frames, got {received}"
        assert req_seen and req_seen[0][0] == MIRROR_MAGIC, "handshake missing"
        assert png.exists() and png.stat().st_size > 2000, "HUD PNG snapshot failed"

    print("[ OK ] g3_mirror.py selftest passed!")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description="AnalG3N Live Screen Mirror & MP4 Recorder for DJI Goggles 3"
    )
    ap.add_argument("--record", nargs="?", const="", default=None,
                    help="Start recording H.264 MP4 immediately (optional output path)")
    ap.add_argument("--debug", action="store_true",
                    help="Show live debug telemetry HUD (FPS, Push Hz, Encode ms, Bitrate, OLED state)")
    ap.add_argument("--burn-debug", action="store_true",
                    help="Also burn the debug HUD into recorded MP4/PNG (default: clean video)")
    ap.add_argument("--audio", nargs="?", const="0", default=None,
                    help="Record synchronized microphone audio into MP4 (macOS avfoundation index, default 0)")
    ap.add_argument("--fps", type=int, default=30, help="Target FPS 1..60 (default 30)")
    ap.add_argument("--half", action="store_true", help="Stream 960x540 half-res (faster 50-60 fps)")
    ap.add_argument("--quality", type=int, default=84, help="JPEG quality 30..95 (default 84)")
    ap.add_argument("--host", default="127.0.0.1", help="Mirror host (default 127.0.0.1)")
    ap.add_argument("--port", type=int, default=5900, help="Local forwarded port (default 5900)")
    ap.add_argument("--web-port", type=int, default=8765, help="Local web dashboard port (default 8765)")
    ap.add_argument("--web", action="store_true", help="Open live dashboard in browser instead of ffplay")
    ap.add_argument("--no-web", action="store_true", help="Disable local web dashboard / OBS MJPEG server")
    ap.add_argument("--serial", default=None, help="ADB device serial (required with multiple online devices)")
    ap.add_argument("--no-adb", action="store_true", help="Skip adb forward (connect directly)")
    ap.add_argument("--headless", action="store_true", help="Record MP4 without opening a viewer window")
    ap.add_argument("--duration", type=float, default=0.0,
                    help="Auto-stop recording after N seconds (headless mode)")
    ap.add_argument("--selftest", action="store_true", help="Run offline end-to-end selftest")
    args = ap.parse_args()

    # The djAI GUI stops the mirror with SIGTERM (Stop button). Turn that into a
    # KeyboardInterrupt so the run loop's `finally` runs ctrl.shutdown() and the
    # goggles' proximity auto-sleep is restored -- same clean exit as Q.
    def _on_term(signum, frame):
        raise KeyboardInterrupt
    try:
        signal.signal(signal.SIGTERM, _on_term)
    except (ValueError, OSError):
        pass

    args.fps = max(1, min(60, args.fps))
    args.quality = max(30, min(95, args.quality))

    ffmpeg_bin = shutil.which("ffmpeg")
    ffplay_bin = shutil.which("ffplay")
    adb_bin = shutil.which("adb")

    if args.selftest:
        return run_selftest(ffmpeg_bin)

    if args.record == "":
        DEFAULT_CAPTURES_DIR.mkdir(parents=True, exist_ok=True)
        args.record = str(DEFAULT_CAPTURES_DIR / f"AnalG3N_{datetime.now().strftime('%Y%m%d_%H%M%S')}.mp4")

    return run_interactive(args, ffmpeg_bin, ffplay_bin, adb_bin)


if __name__ == "__main__":
    raise SystemExit(main())
