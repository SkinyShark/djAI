<div align="center">

# djAI

**Analog FPV on the DJI Goggles 3 — with the radio that is already inside.**<br>
No analog module, no dongle, receive-only. Connect, load, go fly.

<p>
  <a href="https://github.com/SkinyShark/djAI/releases/latest/download/djAI.dmg"><img src="https://img.shields.io/badge/Download-djAI.dmg%20(macOS)-2563EB?style=for-the-badge" alt="Download djAI.dmg"></a>
  <a href="https://github.com/SkinyShark/djAI/releases/latest/download/djAI-Windows.zip"><img src="https://img.shields.io/badge/Download-djAI--Windows.zip%20(untested)-6B7280?style=for-the-badge" alt="Download djAI-Windows.zip (untested)"></a>
</p>
<p>
  <a href="https://github.com/SkinyShark/djAI/releases/latest"><img src="https://img.shields.io/github/v/release/SkinyShark/djAI?style=flat-square&label=Release" alt="Latest release"></a>
  <img src="https://img.shields.io/badge/Maintainer-SkinyShark-111827?style=flat-square" alt="SkinyShark">
  <a href="https://codeberg.org/yi5/AnalG3N"><img src="https://img.shields.io/badge/Fork%20of-yi5%2FAnalG3N-2185D0?style=flat-square&logo=codeberg&logoColor=white" alt="Fork of yi5/AnalG3N"></a>
  <a href="https://github.com/LAP87/OpenDJI"><img src="https://img.shields.io/badge/Upstream-LAP87%2FOpenDJI-1F2937?style=flat-square&logo=github&logoColor=white" alt="Upstream LAP87/OpenDJI"></a>
  <a href="./LICENSE"><img src="https://img.shields.io/badge/License-MIT-F59E0B?style=flat-square" alt="MIT License"></a>
  <img src="https://img.shields.io/badge/RF%20Mode-100%25%20RX--Only-16A34A?style=flat-square" alt="100% RX-Only">
</p>

[A Note from Me](#a-note-from-me) · [Get Started](#get-started) · [The App](#the-djai-app) · [Controls](#in-goggles-controls) · [Safety](#safety-kill-switch--uninstall) · [What's New](#whats-new-in-this-fork) · [From Source](#build--run-from-source) · [Credits](#credits--attribution) · [Support](#support)

</div>

---

## A Note from Me

I have put a lot of time into djAI — many evenings and weekends of measuring, breaking things and fixing them again. I am happy to say that it now all works together:

- **Analog video in the Goggles 3** at 59–60 fps, with about 30 ms glass-to-glass.
- **An app that does the setup for you** — connect, load, go fly. Permanent or RAM-only.
- **Live antenna diversity** for a clean, colourful picture.
- **Video in and video out** — fly your simulator in the goggles, or watch your flight on the computer.
- **Recordings** — watch them in the goggles, or download them in 2 clicks as MP4 or AVI.

It is free and open source, and it will stay that way. If it makes your flying a bit nicer and you ever feel like saying thanks, there is a small [support page](./SUPPORT-ME.md) — no pressure at all. A test report from your setup makes me just as happy.

---

## At a Glance

| | |
|---|---|
| **About 30 ms glass-to-glass** | Measured with a millisecond timer filmed at 240 fps: samples of 29–35 ms (see [the measurement](#-lower-glass-to-glass-latency--measured-40--33-ms)). |
| **59–60 fps NTSC** | On a good signal. A weak signal drops to about 48–57. |
| **One app for macOS** | Download, open, plug in the goggles. Try it in RAM or install it permanently. A first Windows build exists but is **not tested yet**. |
| **Live antenna diversity** | Keeps switching to the best antenna for a clean, colourful picture. |
| **Video in** | Computer screen → goggles, live. Fly your simulator in the goggles. |
| **Video out** | Goggles → computer, live. Watch the analog feed on your screen. |
| **DVR clips in 2 clicks** | Download your recordings from the app as MP4 or original AVI. |
| **In-goggles player** | Watch your recordings on the goggles with a thumbnail gallery. No computer needed. |

> [!IMPORTANT]
> **djAI is a fork.** It is built on **[AnalG3N by `yi5`](https://codeberg.org/yi5/AnalG3N)**, which is built on **[OpenDJI by `LAP87`](https://github.com/LAP87/OpenDJI)**. The internal analog receiver, the menu, the screen mirror and most of the rest are **their** work. What this fork adds is listed under [What's New in This Fork](#whats-new-in-this-fork); full credits are under [Credits & Attribution](#credits--attribution).

---

## Get Started

**What you need**

- **DJI Goggles 3** on firmware **`01.00.1600`** (update first with DJI Assistant 2 if yours is older)
- A **Mac with Apple Silicon** (M1 or newer). A Windows build (64-bit) exists but is **not tested yet**.
- A **USB-C cable**

**Install the app — macOS**

1. **[Download `djAI.dmg`](https://github.com/SkinyShark/djAI/releases/latest/download/djAI.dmg)**.
2. Open it and drag **djAI** onto **Applications**.
3. First start: djAI is not notarized by Apple. If macOS says *"unidentified developer"*, open **System Settings → Privacy & Security**, scroll down and click **"Open Anyway"**. You only do this once.

**Install the app — Windows** *(experimental)*

> **Not tested yet.** The Windows build has not been run against real goggles. Use the macOS app if you can. If you try it anyway, start with **"2 Test analog"** (RAM only) and please report what happens.

1. **[Download `djAI-Windows.zip`](https://github.com/SkinyShark/djAI/releases/latest/download/djAI-Windows.zip)**, right-click → **Extract All**.
2. Open the `djAI` folder and run **`djAI.exe`**. If SmartScreen appears: **More info → Run anyway** (once).
3. On the very first connect click **"Set up USB driver"** and confirm the Windows admin prompt (once). Then replug the goggles.

**Fly**

1. **Connect** the goggles with the USB-C cable. djAI finds them on its own.
2. **Load djAI:** click **"2 Test analog"** to try it in RAM (nothing permanent, a reboot brings back 100% stock), or **"3 Install djAI"** to make it survive a restart.
3. **Go fly:** on the goggles open the DJI menu → **Status → Switch Aircraft → "Analog FPV"**. Hold the stick **UP** (about 0.7 s) for the djAI menu and pick band and channel.

After a permanent install you do not need the computer any more.

> **At your own risk.** The Goggles 3 has **no recovery partition**. RAM mode writes nothing permanent, so start there. The permanent install writes to `/vendor`; the app saves a backup first and can uninstall again. Keep a DJI Assistant 2 reflash path ready. The Goggles N3 is untested with this fork's build.

---

## The djAI App

One window with big buttons. Every step shows a live log, and a help card tells you what to do when something needs you (replug the cable, allow a permission, restart the goggles).

| Button | What it does |
|---|---|
| **▶ Start analog (guided)** | Connects the goggles and loads djAI into RAM. Nothing permanent. |
| **1 Connect & status** | Shows whether the goggles are connected and what is installed. |
| **2 Test analog (RAM)** | Loads djAI into RAM only. Gone after a restart. |
| **3 Install djAI (permanent)** | Writes djAI to `/vendor`. Survives a restart. |
| **Repair / reinstall** | Installs again over an existing install. |
| **Uninstall (100% stock)** | Removes djAI and restores the original files. |
| **Watch video live** | Goggles → computer. Shows the analog feed in a window, with a Stop button. |
| **Get recordings** | Downloads your DVR clips into a `djAI_<date>` folder, as MP4 or original AVI. |
| **Computer screen to goggles** | Computer → goggles, live. For flying a simulator in the goggles. |

- The app notices on its own when you unplug and replug the goggles.
- `adb` is downloaded automatically on first use.
- The video buttons need **`ffmpeg`**, which is **not** included. Connecting, testing, installing and uninstalling work without it. On macOS: `brew install ffmpeg`. The app tells you when it is missing.
- A diagnostics log is written to `~/djAI_installer.log`. Attach it when you report a problem.

---

## In-Goggles Controls

No PC or phone needed after install — everything runs natively on the goggles:

| Action | Control |
|---|---|
| **Open Cascade Menu** | **Hold 5D Stick UP** (`~0.7 s`) anywhere — or press **5D OK** during Analog FPV |
| **Start 5.8 GHz Analog FPV** | DJI **Status → Switch Aircraft → `Analog FPV`** (or toggle inside the menu) |
| **Watch a Recording** | Open the menu → **PLAY RECORDING** → pick a clip → `OK`. **STOP PLAYBACK** returns to live. |
| **Return to Stock DJI O4** | Short-press **BACK** in live Analog view, pick any DJI aircraft, or reboot |
| **Navigate Menu** | `UP / DOWN` move · `OK` open / toggle · `BACK` go up one level · `LEFT / RIGHT` on sliders & the 11×8 channel grid |

---

## Safety, Kill Switch & Uninstall

- **Strictly own hardware & 100% RX-only:** Transmit register space (`TXDFE`) is hard-blocked in the Sparrow2 hook. See [`SECURITY.md`](./SECURITY.md).
- **Zero `/system` writes + self-healing watchdog.**
- **Instant kill switch (no `/vendor` write required):**
  ```sh
  adb shell 'touch /data/local/tmp/odji/DISABLED'
  ```
- **Uninstall / Reinstall / 4-Tier Emergency Stock Restore:**
  ```sh
  ./installer/uninstall.sh
  ```

- **From the app:** the **Uninstall (100% stock)** button does the same without a terminal.

---

## What's New in This Fork

Built on top of **`yi5`'s AnalG3N v9.1**. The fork's focus is a **wider, smoother analog picture** and the ability to **watch your recordings on the goggles**.

### 🛰️ 20 MHz Analog RX — the namesake (`bw20`)

A real-time **20 MHz-wide** analog receive path (`feat(hook/daemon): real-time 20 MHz analog RX by default`) using a **lag-2 FM demodulator** and a dedicated **LK-SRAM DMA ring** on the Sparrow2 Cortex-M7. It is the default receive mode of this fork. *(Added in this fork — not part of the v9.1 base.)* There is no frame-rate measurement for it yet: the clips and the 59–60 fps figures below were taken at **10 MHz**. `set-rxbw 10` / `set-rxbw 20` (appended to `/data/local/tmp/odji/analog.cmd`) switches, and the choice is remembered.

### 🎞️ 59–60 fps NTSC on a good signal, faster DVR & a cleaner picture

Reworked on top of the v9.1 pipeline to hold **59–60 fps NTSC on a good signal** (the OSD reads 59–60; a weak signal drops to about 48–57), which the base did not do reliably on the maintainer's setup:

**What delivers the 59–60 fps — the measured setup**

| | |
|---|---|
| Goggles | DJI Goggles 3, firmware `01.00.1600`, started from RAM |
| Source | NTSC camera + 5.8 GHz analog VTX, strong signal (around `-30 dBm` on the OSD) |
| Receive bandwidth | **10 MHz** — `adb shell 'echo "set-rxbw 10" >> /data/local/tmp/odji/analog.cmd'` (the setting is remembered) |
| Picture settings | defaults: colour (QUALITY) mode, automatic gain, automatic antenna |
| Result | the OSD reads **59–60 fps**; on a weak signal it drops to about 48–57 |

The fork starts in **20 MHz** by default. That path is newer and has no frame-rate measurement yet, so switch to 10 MHz as shown above if you want the setup these numbers come from (`set-rxbw 20` switches back).

- **59–60 fps on a good signal** via **gap-fill + flywheel + a real-time decoder** path, so a brief RF dropout no longer stalls or tears the picture.
- **~2.4× faster MJPEG DVR encoder** (bit-identical NEON) plus raised DVR / decoder / stream thread priorities.
- **Live antenna switch diversity** — the v9.1 base only probed the four RX chains once on a fresh lock and picked one. This fork adds real **switch diversity during reception** in the hook and the daemon (`set-div`), **auto antenna select by signal level**, an on-screen **antenna HUD**, and a hideable top bar.
- **18-step RX gain table + in-stream AGC** that holds the level higher on weak signals.
- **Demod & colour fixes:** corrected NTSC colour V-axis (yellow was green, red was pink), field parity, interlace bob, a circle-fit **DC-offset tracker** (fixes a rolling picture), and clean gap-edge handling.

### ⚡ Lower glass-to-glass latency — measured ~40 → ~33 ms

The v9.1 display path repainted the **whole** 1920×1080 OLED surface whenever the active buffer changed. The compositor double-buffers and hands back an *alternating* DMA-BUF, so that fired on essentially every flip — and because those surfaces are uncached / write-combined, writing a full frame costs about **6.9 ms** on its own.

This fork tracks, **per surface**, the rows each buffer still owes and paints only the union of *(rows owed ∪ the current dirty band)*, over-approximated to one contiguous range — always a superset of what changed, so it is never stale and never out of bounds. It falls back to a full repaint the first time it touches a surface and after the menu/composite path writes the buffers (`mods/mods/sdr-view/sdr_view.c`).

- **Blit `~6.9 ms` → `~2.2 ms`**, SHM-commit → OLED repush `~7 ms` → `~3 ms`, view loop `90` → `210 fps` in the clean 4-strip steady state — about **4–5 ms off** the software critical path.
- A live **`lat_ms_avg` / `lat_ms_max`** counter was added to the daemon's `analog.status` (`sdr/s2_sdr_daemon.c`); it times our own path only (USB-in → demod/TBC → blit, not camera/VTX or the panel), so the win is observable on-device.

**Measured glass-to-glass** (camera → VTX → goggles), filmed with a phone at **240 fps** — a giant millisecond timer on a screen is captured by the analog camera and shown in the eyepiece; in each video frame *screen digit − eyepiece digit* is the full-chain latency:

| | Before (v9.1 path) | After (this fork) |
|---|---|---|
| **Glass-to-glass** | **~40 ms** | **~33 ms** |
| of which, software path | ~8 ms | **~4 ms** |

Clean sample pairs after the change: `690/657 = 33 ms`, `324/289 = 35 ms`, `457/~428 ≈ 29 ms`. The remaining ~33 ms is camera + analog field time + panel — hardware, not software. *(Filmed at 240 fps, so one video frame is about 4 ms. With the analog field jitter on top, read the figures as accurate to a few milliseconds; the on-device blit numbers above point the same way.)*

### 📼 In-Goggles Recordings Player — watch your DVR clips on the goggles, no PC needed

The goggles record your analog FPV to the SD card as MJPEG-in-AVI (folder `DCIM/djAI/`). Until now, watching those clips meant pulling the card or mirroring to a PC — and the goggles' own stock DJI gallery can't see them. This fork lets you **play them back on the goggles themselves**:

- **Freestanding baseline-JPEG decoder (`sdr/dvr_mjdec.h`)** — a dependency-free, `-nostdlib`-friendly MJPEG decoder written as the exact inverse of AnalG3N's DVR encoder (`dvr_mjpeg.h`): Huffman, zig-zag dequant, integer IDCT, 4:2:0 chroma, YCbCr→RGB. Checked against `ffmpeg` on recorded clips (mean difference about `0.5/255`). It decodes straight into the same `640×360` ARGB display buffer the live path uses.
- **Playback engine in the SDR daemon (`sdr/s2_sdr_daemon.c`)** — walks the AVI `movi` chunks, honours the recorded frame rate, decodes each frame into the display SHM and loops the clip. It runs on its **own thread and needs no RF signal at all** — playback is completely independent of the live receive path.
- **Transport controls via `analog.cmd`** — `play N` (open clip number `N`), `play /path`, `play-pause`, `play-next` / `play-prev`, `play-seek`, `play-list`, `play-stop` (back to live). A commit-choke keeps the live view coherent so switching between live and playback is seamless.
- **Thumbnail gallery in the menu (`mods/mods/analog-menu/analog_menu.c`, `sdr/dvr_thumb.h`)** — **PLAY RECORDING** in the Analog category opens a gallery: 4×3 preview pictures per page, each with clip number and duration. The arrows move the selection, `OK` plays the clip, `BACK` leaves the gallery. The daemon builds the previews itself (one decoded frame per clip, scaled to 240×135, cached under `/data/local/tmp/odji/thumbs/`), so they also appear for clips recorded earlier. A short `BACK` press during playback stops the clip and returns to the gallery; **STOP PLAYBACK** returns to live.
- **Recordings land on the real SD card** — the DVR now writes clips to the actual removable card (`/mnt/media_rw/sdcard0/DCIM/djAI/`) and keeps a storage reserve.

### 🔧 Throughput & plumbing

- **24 KiB USB3 TX requests** and a reworked streaming **epoch** with strip slack.
- **Fast vertical re-lock** and strip diagnostics for quicker recovery after a signal drop.

> Run this fork **RAM-only** and it is reversible exactly like upstream — reboot the goggles and you are back to 100% stock DJI. The permanent installer (Option A) writes to `/vendor`; undo it any time with `installer/uninstall.sh`.

---

## Build & Run from Source

> **Note:** `installer/payload/` holds this fork's build (md5-identical to what runs on the device). These binaries have been run from RAM **and** permanently installed (Option A) on a DJI Goggles 3 on firmware `01.00.1600` — installed, power-cycled, and analog came back up on its own. **Do this at your own risk:** the Goggles 3 has **no recovery partition**, so keep a DJI Assistant 2 reflash path ready and check the stock backup the installer saves under `installer/backups/` before you flash. The Goggles N3 hook is still untested. Option B deploys binaries you built yourself (`sdr/build.sh`, `make -C mods`); `installer/build_payload.sh` rebuilds the payload.

### Graphical Installer from the Checkout

Double-click **`installer/djAI_Installer.command`** (macOS Finder) or run:

```sh
python3 installer/djai_installer.py
```

One window, big buttons — **Connect & Status · Try in RAM · Install · Repair · Uninstall** — plus a **Video** row: watch the analog feed live on the computer (`live.mjpg` → ffplay), pull your DVR recordings off the goggles, or push a video onto them. Every button has a live log and a help card for every situation: if the USB link drops, SELinux needs a second poke, ffmpeg is missing, or a reboot is due, it tells you exactly what to click or which cable to replug. Pure Python/Tkinter. From a checkout you need `adb` and `toolya` yourself (the app downloads or ships them); the Video row uses `ffmpeg`/`ffplay`. `python3 installer/djai_installer.py --demo` walks the whole flow with no goggles attached.

### Option A — One-Click Permanent Install (DJI Goggles 3)

```sh
# macOS / Linux (or double-click installer/Install_Analog_FPV.command / installer/install.bat)
./installer/install.sh
```

### Option B — Try Without Installing (100% RAM-Only, Goggles 3 & N3)

Makes **zero** changes to `/vendor` or `/system` — rebooting the goggles immediately restores 100% stock firmware:

```sh
./sdr/odji_analog_start.sh        # Deploy to RAM (/data/local/tmp/odji/) and launch live
./sdr/odji_analog_start.sh --stop # Revert RF & restore stock UI immediately
```

---

## Supported Hardware

| Goggles | Board / Firmware | Support Mode |
|---|---|---|
| **DJI Goggles 3** | `e3t_zv902` · fw `01.00.1600` (`10.00.67.17`) | **djAI app** (permanent or RAM) · scripts in `installer/` and `sdr/` |
| **DJI Goggles N3** | `e3t_zv300` · fw `01.00.0900` | **RAM-Only Volatile Mode** from source (`sdr/odji_analog_start.sh`) — untested with this fork's build |

| Computer | Status |
|---|---|
| **macOS, Apple Silicon** | **Supported** — djAI app (`djAI.dmg`) |
| **Windows, 64-bit** | **Experimental, not tested yet** — djAI app (`djAI-Windows.zip`) |
| **macOS Intel / Linux** | From source only. |

> This repository ships **zero** proprietary DJI firmware images or binaries.

---

## What You Get

*(All of the following is upstream AnalG3N by `yi5`. This fork's own additions are listed under [What's New in This Fork](#whats-new-in-this-fork).)*

- **Internal 5.8 GHz Analog VRX + SD-Card DVR** — Runs directly on the goggles' own built-in Sparrow2 radio. Supports **11 bands / 88 channels**, 5.8 GHz auto-scanner, 4-antenna diversity, `4:3` / `16:9` / `ZOOM`, and real-time MJPEG-AVI DVR (this fork writes to `DCIM/djAI/` on the SD card).
- **`v9.1` 4-Strip Beam-Raced Pipeline + Hardware OLED VSync Genlock** — Reworked end-to-end from Cortex-M7 firmware to OLED DMA-BUF with **4-strip quarter-field beam-racing** (`~5.0 ms` PAL / `~4.2 ms` NTSC strip cadence), zero stale-frame FIFO queuing, cross-process futex wakeups, 3-core AArch64 NEON demod & blitting, and a **Goggles 3 hardware-gated `OLED REFRESH` setting** (`100HZ GENLOCK` / `100HZ LOW-LAT` / `60HZ ECO` — automatically hidden on 60 Hz Goggles N3).
- **Native DJI-Style Cascade Menu** — Clean 3-column menu docked to the left or right edge with simple 4-button navigation (`UP / DOWN / OK / BACK`) and full stock-UI input isolation.
- **Live 1080p USB Screen Mirror & Recorder** — Mirror your goggles' live display to your PC or OBS over USB-C (`tools/g3_mirror.py`) with automatic OLED keep-awake, optional telemetry HUD, PNG snapshots, and H.264 MP4 recording.
- **Everyday Quality-of-Life Mods (active in stock O4 mode too)** — O4 calibration-banner auto-hide, granular audio policy + hardware buzzer volume + 6 sound packs, 7 hot-reloadable themes + Night Green tint + OLED wallpapers (this fork ships two of its own), and a safe internal log cleaner.
- **Safe & Stock-First by Design** — Boots 100% into stock DJI O4 every time, makes **zero writes to `/system`**, hard-blocks all RF transmit registers (`100% RX-only`), has a self-healing black-screen watchdog, and uninstalls cleanly back to factory stock.

---

## Credits & Attribution

This project stands entirely on the work of others. Please credit them, not this fork, for the core:

| Project | Author | Role |
|---|---|---|
| **[OpenDJI](https://github.com/LAP87/OpenDJI)** | **[`LAP87`](https://github.com/LAP87/OpenDJI)** | Original Sparrow2 die research, DUML/root tooling, and the `odji-mods` `LD_PRELOAD` loader architecture. `Copyright (c) 2026 LAP87`, MIT. |
| **[AnalG3N](https://codeberg.org/yi5/AnalG3N)** | **[`yi5`](https://codeberg.org/yi5/AnalG3N)** ([GitHub mirror](https://github.com/0x796935/AnalG3N)) | The internal 5.8 GHz analog VRX, SD-card DVR, v9.1 4-strip beam-raced pipeline, OLED VSync genlock, native cascade UI, USB screen mirror, and the full QoL suite. MIT at the forked v9.1 (upstream is now GPL-3.0-or-later). |
| **djAI** (this fork) | `SkinyShark` | 20 MHz wide analog RX path; 59–60 fps (good-signal) NTSC rework (gap-fill + flywheel + RT decoder); ~2.4× faster MJPEG DVR encoder; live antenna switch diversity + auto-select + HUD; 18-step gain table + in-stream AGC; NTSC colour/parity/DC-tracker demod fixes; lower glass-to-glass latency (per-surface dirty-band OLED blit, ~40 → ~33 ms measured); recordings to the real SD card; and the in-goggles MJPEG recordings player (decoder + playback engine + menu). |
| **[toolya](https://toolya.dev)** | grom-labs | SELinux helper used by the installer. AGPL-3.0; shipped inside the djAI app with its licence and notice. Complete source incl. our change: [SkinyShark/toolya](https://github.com/SkinyShark/toolya). |
| **[stb_image](https://github.com/nothings/stb)** | Sean Barrett | The integer IDCT in the recordings decoder (`sdr/dvr_mjdec.h`) follows stb_image's (public domain / MIT). |

"DJI", "Goggles N3", and "Goggles 3" are trademarks of DJI. This is an independent open-source project for personally owned hardware and is **not affiliated with or endorsed by DJI**.

---

## Support

djAI is a free hobby project and nobody has to pay anything. If you enjoy it and would like to give a little back, you can find how on the **[support page](./SUPPORT-ME.md)** — even a very small amount is appreciated. A star, a test report or a bug report helps just as much.

---

## Attribution

djAI is **open source under the MIT License** — see [`LICENSE`](./LICENSE) and [`mods/NOTICE`](./mods/NOTICE). It is based on the **MIT-licensed AnalG3N v9.1** snapshot; the original MIT copyright notice is preserved there. Note that upstream AnalG3N has since been **relicensed to GPL-3.0-or-later** for its newer versions, which are not part of this fork.

- djAI is an independent fork of **[AnalG3N](https://codeberg.org/yi5/AnalG3N)** by **`yi5`**,
- which is derived from **[OpenDJI](https://github.com/LAP87/OpenDJI)** by **`LAP87`** (`Copyright (c) 2026 LAP87`, MIT).

Please keep the attribution chain intact and credit `yi5` and `LAP87` for the core project.

The djAI app additionally bundles **toolya** (© grom-labs, **AGPL-3.0**). Its licence and notice are inside the app (`installer/licenses/`), and the complete corresponding source is published at **https://github.com/SkinyShark/toolya**.
