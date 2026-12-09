#!/usr/bin/env python3
"""Live video output of the analog picture on a computer, over adb.

The daemon compresses every decoded picture to JPEG (after the decoder, in the DVR thread) and writes
the MJPEG stream into a FIFO; nothing is stored on the SD card. This script starts that output, shows it
with ffplay and, with -o FILE, also saves the unchanged stream (use .mkv or .avi).

usage: live_view.py [-o out.mkv] [-n seconds] [--no-window] [--fps 60]
"""
import argparse, subprocess, sys, time

CMD = "/data/local/tmp/odji/analog.cmd"
FIFO = "/data/local/tmp/odji/live.mjpg"


def cmd(line):
    subprocess.run(["adb", "shell", f"echo '{line}' >> {CMD}"], check=False)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--out")
    ap.add_argument("-n", "--seconds", type=float, default=0.0)
    ap.add_argument("--no-window", action="store_true")
    ap.add_argument("--fps", default="60")
    a = ap.parse_args()

    cmd("live-start")
    time.sleep(0.5)
    src = subprocess.Popen(["adb", "exec-out", f"cat {FIFO}"], stdout=subprocess.PIPE, bufsize=0)
    sinks = []
    if not a.no_window:
        sinks.append(subprocess.Popen(["ffplay", "-loglevel", "error", "-fflags", "nobuffer", "-flags",
                                       "low_delay", "-framedrop", "-window_title", "analog RX",
                                       "-f", "mjpeg", "-i", "-"], stdin=subprocess.PIPE))
    if a.out:
        sinks.append(subprocess.Popen(["ffmpeg", "-loglevel", "error", "-y", "-f", "mjpeg", "-framerate",
                                       a.fps, "-i", "-", "-c", "copy", a.out], stdin=subprocess.PIPE))
    t0 = time.time()
    nbytes = frames = 0
    try:
        while True:
            chunk = src.stdout.read(65536)
            if not chunk:
                break
            nbytes += len(chunk)
            frames += chunk.count(b"\xff\xd8\xff")
            for s in sinks:
                s.stdin.write(chunk)
            if a.seconds and time.time() - t0 >= a.seconds:
                break
    except (BrokenPipeError, KeyboardInterrupt):
        pass
    dt = max(time.time() - t0, 1e-3)
    print(f"~{frames} pictures in {dt:.1f} s = {frames / dt:.1f}/s, {nbytes / dt / 1e6:.2f} MB/s", file=sys.stderr)
    cmd("live-stop")
    src.kill()
    for s in sinks:
        try:
            s.stdin.close()
            s.wait(timeout=10)
        except Exception:
            pass


if __name__ == "__main__":
    main()
