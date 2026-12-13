# Sharing the analog picture

In the goggles: **Video › Share my picture**.

| Choice | What runs on the goggles | Where to watch |
|---|---|---|
| Through the cable | the picture server | the djAI app opens it in your browser |
| Own WiFi hotspot | the server + a WiFi "djAI-xxxx" on 2.4 GHz | join it, open `http://192.168.43.1:8080` |
| My WiFi network | the server + the goggles join your WiFi | the address the menu shows, `:8080` |

Name and password of the hotspot show in the menu. For "My WiFi network", set your
WiFi once in the djAI app (tile **Goggles WiFi**).

- `djai_cast.c` – the picture server: reads the JPEG pictures the receiver writes while
  live output is on and serves them over HTTP (`/` page, `/live.mjpg` stream for VLC/OBS,
  `/frame.jpg`). Live output runs only while someone watches; a slow viewer skips
  pictures and never holds the others back. `sh test_cast.sh` checks it on a computer.
- `djai_share.sh` – switches it all: `cable`, `hotspot`, `join`, `off`. Uses only what
  the goggles have (their WiFi driver, hostapd, dnsmasq, wpa_supplicant, busybox) and
  writes its own files under `/data/local/tmp/odji/wifi/`, never the goggles' WiFi settings.
- `build.sh` – builds the server into `mods/build/` (shipped with the UI mods).

2.4 GHz on purpose: a 5 GHz hotspot sits next to the 5.8 GHz analog band.
