#!/usr/bin/env python3
# Minimaler eyepiece-PC-Sender: Mac-Screen -> ffmpeg H.264 (1920x1080, AnnexB mit AUD)
# -> EP-Protokoll -> TCP 127.0.0.1:42420 (adb forward zum eyepiece_bridge).
import os, signal, socket, struct, subprocess, sys, threading, time

HOST, PORT = "127.0.0.1", 42420

# --- clean shutdown ---------------------------------------------------------
# On Stop the GUI sends SIGTERM to our process group. Python's default SIGTERM
# exits WITHOUT running the finally block, so ffmpeg would be orphaned and keep
# capturing the screen (the stop "hangs"). Catch it and kill ffmpeg ourselves.
_live = {"ff": None, "sock": None}

def _shutdown(*_):
    p = _live.get("ff")
    if p and p.poll() is None:
        try: p.kill()
        except Exception: pass
    try:
        if _live.get("sock"): _live["sock"].close()
    except Exception: pass
    os._exit(0)

signal.signal(signal.SIGTERM, _shutdown)
signal.signal(signal.SIGINT, _shutdown)

# --- macOS screen-recording permission --------------------------------------
# Check WITHOUT prompting (CGPreflight...); only pop the system dialog
# (CGRequest...) when the permission is actually missing. So a user who already
# granted it never sees the macOS window again.
def _cg():
    import ctypes
    return ctypes.CDLL("/System/Library/Frameworks/"
                       "CoreGraphics.framework/CoreGraphics")

def screen_access_granted():
    if sys.platform != "darwin":
        return True
    try:
        cg = _cg(); cg.CGPreflightScreenCaptureAccess.restype = __import__("ctypes").c_bool
        return bool(cg.CGPreflightScreenCaptureAccess())
    except Exception:
        return True   # can't tell -> don't block the user

def request_screen_access():
    try:
        cg = _cg(); cg.CGRequestScreenCaptureAccess.restype = __import__("ctypes").c_bool
        return bool(cg.CGRequestScreenCaptureAccess())
    except Exception:
        return False
W, H, FPS = 1920, 1080, 100
AVF_SCREEN = sys.argv[1] if len(sys.argv) > 1 else "3:none"  # avfoundation Screen-Index

EP_VIDEO, EP_STREAM = 0x01, 0x04
EP_CODEC_H264 = 0
FLAG_KEY = 0x01

def hdr(t, flags, length):
    return struct.pack("<BBBBI", ord('E'), ord('P'), t, flags, length)

def reader(sock):
    # back-channel (POSE/LOG/INFO/FRAME): drain it, print LOG lines
    buf = b""
    try:
        while True:
            d = sock.recv(65536)
            if not d:
                print("[ep] bridge closed rx"); return
            buf += d
            while len(buf) >= 8:
                m0, m1, t, fl, ln = struct.unpack("<BBBBI", buf[:8])
                if m0 != ord('E') or m1 != ord('P') or len(buf) < 8 + ln:
                    break
                payload = buf[8:8+ln]; buf = buf[8+ln:]
                if t == 0x83:  # LOG
                    sys.stderr.write("[bridge] " + payload.decode("utf-8","replace").rstrip() + "\n")
                elif t == 0x85:  # INFO
                    print("[ep] INFO:", payload.hex())
    except Exception as e:
        print("[ep] reader end:", e)

def main():
    # Screen-recording permission: only prompt if it is NOT already granted.
    if not screen_access_granted():
        print("[ep] screen-recording permission missing - asking macOS once…")
        request_screen_access()          # opens the system dialog this once
        if not screen_access_granted():
            print("[ep] NEED-SCREEN-PERMISSION")
            sys.exit(5)

    print(f"[ep] verbinde {HOST}:{PORT} …")
    s = socket.create_connection((HOST, PORT), timeout=10)
    _live["sock"] = s
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    threading.Thread(target=reader, args=(s,), daemon=True).start()

    # EP_STREAM: width,height,codec,fps,layout,rsv
    st = struct.pack("<HHBBBB", W, H, EP_CODEC_H264, FPS, 0, 0)
    s.sendall(hdr(EP_STREAM, 0, len(st)) + st)
    print("[ep] STREAM gesendet", W, H, FPS)

    ff = [
        "ffmpeg","-hide_banner","-loglevel","error",
        "-f","avfoundation","-capture_cursor","1","-framerate",str(FPS),
        "-i",AVF_SCREEN,
        "-vf",f"fps={FPS},scale={W}:{H}:force_original_aspect_ratio=decrease:flags=lanczos,pad={W}:{H}:(ow-iw)/2:(oh-ih)/2,format=yuv420p",
        "-c:v","h264_videotoolbox","-profile:v","high","-realtime","1","-allow_sw","0",
        "-b:v","40M","-maxrate","48M","-g",str(FPS),
        "-r",str(FPS),"-fps_mode","cfr",
        "-bsf:v","h264_metadata=aud=insert",   # AUD-Marker erzwingen (VT setzt keine)
        "-f","h264","-",
    ]
    print("[ep] starte ffmpeg:", " ".join(ff))
    p = subprocess.Popen(ff, stdout=subprocess.PIPE, bufsize=0)
    _live["ff"] = p

    AUD = b"\x00\x00\x00\x01\x09"
    data = b""
    au_count = 0
    t0 = time.monotonic()
    def flush_au(au):
        nonlocal au_count
        if not au or len(au) < 5:
            return
        # Keyframe, wenn IDR(5) oder SPS(7) enthalten
        key = False
        i = 0
        while i < len(au)-4:
            if au[i]==0 and au[i+1]==0 and (au[i+2]==1 or (au[i+2]==0 and au[i+3]==1)):
                off = 3 if au[i+2]==1 else 4
                if i+off < len(au):
                    nal = au[i+off] & 0x1f
                    if nal in (5,7): key = True
                i += off
            else:
                i += 1
        pts = int((time.monotonic()-t0)*1_000_000)
        vh = struct.pack("<QBBBB", pts, EP_CODEC_H264, 0,0,0)
        try:
            s.sendall(hdr(EP_VIDEO, FLAG_KEY if key else 0, len(vh)+len(au)) + vh + au)
        except Exception as e:
            print("[ep] send fail:", e); raise
        au_count += 1
        if au_count % 60 == 0:
            print(f"[ep] {au_count} AUs gesendet")

    try:
        # Stream in Access Units splitten anhand der AUD-Startcodes
        while True:
            chunk = p.stdout.read(65536)
            if not chunk:
                break
            data += chunk
            while True:
                idx = data.find(AUD, 1)  # next AUD after position 0
                if idx < 0:
                    break
                flush_au(data[:idx])
                data = data[idx:]
    except KeyboardInterrupt:
        pass
    finally:
        if data:
            flush_au(data)
        try:
            p.kill()            # hard stop: videotoolbox ffmpeg can ignore TERM
        except Exception:
            pass
        try:
            s.close()
        except Exception:
            pass
        print("[ep] Ende, AUs:", au_count)

if __name__ == "__main__":
    main()
