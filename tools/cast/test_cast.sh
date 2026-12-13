#!/bin/sh
# Checks djai_cast on a computer (no goggles): a stand-in daemon writes JPEGs into the
# FIFO after live-start; the page, the stream and one picture must come out, and live
# output must be switched off again after the last viewer left.
set -eu
cd "$(dirname "$0")"
W="$(mktemp -d)"
trap 'kill $CAST $FEED 2>/dev/null; rm -rf "$W"' EXIT
cc -O2 -Wall -Wextra -o "$W/djai_cast" djai_cast.c
PORT=18080
"$W/djai_cast" -p $PORT -f 25 -d "$W" 2>"$W/cast.log" &
CAST=$!

# the stand-in daemon: waits for live-start, then writes pictures until live-stop
python3 - "$W" <<'EOF' &
import os, sys, time
w = sys.argv[1]
cmd, fifo = os.path.join(w, "analog.cmd"), os.path.join(w, "live.mjpg")
def last():
    try: return open(cmd).read().split()[-1]
    except Exception: return ""
# a small, valid baseline JPEG (8x8 grey)
jpg = bytes.fromhex(
    "ffd8ffe000104a46494600010100000100010000ffdb004300080606070605080707070909080a0c140d0c0b0b0c1912130f"
    "141d1a1f1e1d1a1c1c20242e2720222c231c1c2837292c30313434341f27393d38323c2e333432ffc0000b080008000801"
    "011100ffc4001f0000010501010101010100000000000000000102030405060708090a0bffc400b510000201030302040305"
    "0504040000017d01020300041105122131410613516107227114328191a1082342b1c11552d1f02433627282090a161718"
    "191a25262728292a3435363738393a434445464748494a535455565758595a636465666768696a737475767778797a8384"
    "85868788898a92939495969798999aa2a3a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8"
    "d9dae1e2e3e4e5e6e7e8e9eaf1f2f3f4f5f6f7f8f9faffda0008010100003f00fbd3ffd9")
t0 = time.time()
while last() != "live-start" and time.time() - t0 < 10: time.sleep(0.05)
fd = os.open(fifo, os.O_WRONLY)
while last() == "live-start" and time.time() - t0 < 20:
    os.write(fd, b"junk" + jpg[:40]); os.write(fd, jpg[40:])   # split writes, junk in between
    time.sleep(0.02)
EOF
FEED=$!

sleep 0.5
bad=0
curl -s "http://127.0.0.1:$PORT/" | grep -q "live.mjpg" || { echo "FAILED: the page"; bad=1; }
curl -s -m 2 "http://127.0.0.1:$PORT/live.mjpg" -o "$W/stream" || true
n=$(python3 -c "import sys; print(open(sys.argv[1],'rb').read().count(b'\xff\xd8'))" "$W/stream")
[ "$n" -ge 10 ] || { echo "FAILED: only $n pictures in 2 s"; bad=1; }
[ "$n" -le 60 ] || { echo "FAILED: $n pictures in 2 s, more than 25 a second"; bad=1; }
curl -s -m 3 "http://127.0.0.1:$PORT/frame.jpg" -o "$W/one.jpg"
python3 -c "import sys; d=open(sys.argv[1],'rb').read(); sys.exit(0 if d[:2]==b'\xff\xd8' and d[-2:]==b'\xff\xd9' and d.count(b'\xff\xd8')==1 else 1)" "$W/one.jpg" \
    || { echo "FAILED: one picture"; bad=1; }
[ "$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PORT/nothing")" = 404 ] || { echo "FAILED: 404"; bad=1; }
grep -q "viewers=" "$W/cast.state" || { echo "FAILED: cast.state"; bad=1; }
sleep 3.5
[ "$(tail -1 "$W/analog.cmd")" = live-stop ] || { echo "FAILED: live output not switched off"; bad=1; }
kill $CAST; wait $CAST 2>/dev/null || true
[ ! -e "$W/cast.pid" ] || { echo "FAILED: cast.pid left behind"; bad=1; }

# own hotspot (-c): phones checking for internet, and other names, are sent to the page
mkdir -p "$W/c"
"$W/djai_cast" -p $((PORT + 1)) -d "$W/c" -c 127.0.0.1 2>"$W/c.log" &
CAST=$!
sleep 0.4
U="http://127.0.0.1:$((PORT + 1))"
got() { curl -s -o /dev/null -w '%{http_code} %{redirect_url}' "$@"; }
[ "$(got -H 'Host: captive.apple.com' "$U/hotspot-detect.html")" = "302 $U/" ] || { echo "FAILED: iPhone check not sent to the page"; bad=1; }
[ "$(got -H 'Host: connectivitycheck.gstatic.com' "$U/generate_204")" = "302 $U/" ] || { echo "FAILED: Android check not sent to the page"; bad=1; }
[ "$(got -H 'Host: example.com' "$U/")" = "302 $U/" ] || { echo "FAILED: another name not sent to the page"; bad=1; }
curl -s "$U/" | grep -q "live.mjpg" || { echo "FAILED: the page at our own address"; bad=1; }
kill $CAST; wait $CAST 2>/dev/null || true
[ $bad = 0 ] && echo "djai_cast: all checks passed ($n pictures in 2 s)" || { cat "$W/cast.log"; exit 1; }
