<div align="center">

# AnalG3N

**Internal 5.8 GHz Analog FPV, Custom Cascade UI, Live USB Screen Mirror & QoL Suite**<br>
for **DJI Goggles 3** & **DJI Goggles N3** — *zero external VRX hardware required.*

<p>
  <a href="https://codeberg.org/yi5/AnalG3N"><img src="https://img.shields.io/badge/Primary%20Repo-Codeberg-2185D0?style=flat-square&logo=codeberg&logoColor=white" alt="Codeberg"></a>
  <a href="https://codeberg.org/yi5/AnalG3N/src/branch/main/CHANGELOG.md"><img src="https://img.shields.io/badge/Release-v9.1%20Genlock%20%2B%204--Strip-00B8A9?style=flat-square" alt="Release v9.1"></a>
  <a href="https://codeberg.org/yi5/AnalG3N"><img src="https://img.shields.io/badge/Goggles-DJI%20G3%20%7C%20N3-1F2937?style=flat-square" alt="DJI Goggles 3 and N3"></a>
  <a href="https://codeberg.org/yi5/AnalG3N/src/branch/main/SECURITY.md"><img src="https://img.shields.io/badge/RF%20Mode-100%25%20RX--Only-16A34A?style=flat-square" alt="100% RX-Only"></a>
  <a href="https://codeberg.org/yi5/AnalG3N/src/branch/main/LICENSE"><img src="https://img.shields.io/badge/License-MIT-F59E0B?style=flat-square" alt="MIT License"></a>
  <a href="https://github.com/LAP87/OpenDJI"><img src="https://img.shields.io/badge/Fork%20of-LAP87%2FOpenDJI-6366F1?style=flat-square&logo=github&logoColor=white" alt="Fork of LAP87/OpenDJI"></a>
</p>

[Features](#what-you-get) · [Install](#quick-start) · [Controls](#in-goggles-controls) · [Screen Mirror](#live-usb-screen-mirror--recorder) · [v9.1 Pipeline](#under-the-hood) · [Safety & Uninstall](#safety-kill-switch--uninstall)

</div>

---

> [!TIP]
> **Yes, we know what you just read.** Relax — it stands for **Anal**og + **G3** + **N**3.
> We strictly keep `nal` lowercase so your eyes lock onto *Analog* (5.8 GHz CVBS FPV) and not an HR complaint. Your goggles are finally getting native analog video without strapping a brick to the front — **please don't make it weird.**

> [!NOTE]
> **Primary Repository & Attribution:** **AnalG3N** is maintained on **[Codeberg (`codeberg.org/yi5/AnalG3N`)](https://codeberg.org/yi5/AnalG3N)** and automatically mirrored to [GitHub](https://github.com/0x796935/AnalG3N).
> It is an independent MIT-licensed fork of **[LAP87/OpenDJI](https://github.com/LAP87/OpenDJI)**. All original upstream Sparrow2 die research, DUML/root tooling, and the `odji-mods` loader architecture belong to **[LAP87](https://github.com/LAP87/OpenDJI)**.

---

## What You Get

- **Internal 5.8 GHz Analog VRX + SD-Card DVR** — Runs directly on the goggles' own built-in Sparrow2 radio. Supports **11 bands / 88 channels**, 5.8 GHz auto-scanner, 4-antenna diversity, `4:3` / `16:9` / `ZOOM`, and real-time MJPEG-AVI DVR (`/sdcard/DCIM/AnalG3N/`).
- **`v9.1` 4-Strip Beam-Raced Pipeline + Hardware OLED VSync Genlock** — Reworked end-to-end from Cortex-M7 firmware to OLED DMA-BUF with **4-strip quarter-field beam-racing** (`~5.0 ms` PAL / `~4.2 ms` NTSC strip cadence), zero stale-frame FIFO queuing, cross-process futex wakeups, 3-core AArch64 NEON demod & blitting, and a **Goggles 3 hardware-gated `OLED REFRESH` setting** (`100HZ GENLOCK` / `100HZ LOW-LAT` / `60HZ ECO` — automatically hidden on 60 Hz Goggles N3!).
- **Native DJI-Style Cascade Menu** — Clean 3-column menu docked to the left or right edge with simple 4-button navigation (`UP / DOWN / OK / BACK`) and full stock-UI input isolation.
- **Live 1080p USB Screen Mirror & Recorder** — Mirror your goggles' live display to your PC or OBS over USB-C (`tools/g3_mirror.py`) with automatic OLED keep-awake while sitting on your desk, optional telemetry HUD, PNG snapshots, and H.264 MP4 recording.
- **Everyday Quality-of-Life Mods (Active in Stock O4 Mode Too!)**
  - **O4 Camera Calibration Auto-Hide** — Automatically hides the persistent O4 corner banner after 15 s (or immediately / stock) while preserving critical alerts and the Status page notice.
  - **Audio Policy, Hardware Volume & Sound Packs** — Independently mute DJI menu beeps, DJI warnings, or AnalG3N ticks; slide physical buzzer PWM volume `0%–100%`; pick from 6 sound profiles or hit 1-click Silent Flight.
  - **Themes, Night Green Tint & 7 OLED Wallpapers** — 7 hot-reloadable themes, optional system-wide Night Green tint for stock DJI menus/OSD (never touches live O4 video or red alerts), and 7 bundled 1920×1080 OLED wallpapers.
  - **Safe Internal Log Cleaner** — Frees hidden `/blackbox` flash bloat causing "not enough storage" popups while hard-blocking any access to SD-card footage, `/cali`, `/vendor`, `/system`, or symlinks.
- **Safe & Stock-First by Design** — Boots 100% into stock DJI O4 digital mode every time, makes **zero writes to `/system`**, hard-blocks all RF transmit registers (`100% RX-only`), includes a self-healing black-screen watchdog, and uninstalls cleanly back to factory stock.

---

## Supported Hardware

| Goggles | Board / Firmware | Support Mode |
|---|---|---|
| **DJI Goggles 3** | `e3t_zv902` · fw `01.00.1600` (`10.00.67.17`) | **Permanent One-Click Installer** (`installer/`) + **RAM-Only Volatile Mode** |
| **DJI Goggles N3** | `e3t_zv300` · fw `01.00.0900` | **RAM-Only Volatile Mode** (`sdr/odji_analog_start.sh`) |

> Update Goggles 3 to firmware `01.00.1600` via *DJI Assistant 2* before running the permanent installer. This repository ships **zero** proprietary DJI firmware images or binaries.

---

## Quick Start

### Option A — One-Click Permanent Install (DJI Goggles 3)

Plug your Goggles 3 into your PC/Mac via USB-C and run:

```sh
# macOS / Linux (or double-click installer/Install_Analog_FPV.command on macOS / installer/install.bat on Windows)
./installer/install.sh
```

The installer checks firmware compatibility, enables session ADB root, backs up your stock `/vendor/lib64/gps.default.so`, runs a live pre-flight verification before patching, installs the open-source `v9.0` stack into `/vendor/odji/`, and starts it live. See [`installer/README.txt`](https://codeberg.org/yi5/AnalG3N/src/branch/main/installer/README.txt) for prerequisites (`adb`, `libusb`, `toolya`).

### Option B — Try Without Installing (100% RAM-Only, Goggles 3 & N3)

Makes **zero** changes to `/vendor` or `/system` — rebooting the goggles immediately restores 100% stock firmware:

```sh
./sdr/odji_analog_start.sh        # Deploy to RAM (/data/local/tmp/odji/) and launch live
./sdr/odji_analog_start.sh --stop # Revert RF & restore stock UI immediately
```

---

## In-Goggles Controls

No PC or phone needed after install — everything runs natively on the goggles:

| Action | Control |
|---|---|
| **Open AnalG3N Cascade Menu** | **Hold 5D Stick UP** (`~0.6 s`) anywhere — or press **5D OK** during Analog FPV |
| **Start 5.8 GHz Analog FPV** | Open DJI **Status → Switch Aircraft → `Analog FPV`** (or toggle inside the AnalG3N menu) |
| **Return to Stock DJI O4** | Short-press **BACK** in live Analog view, pick any DJI aircraft, or reboot |
| **Navigate Cascade Menu** | `UP / DOWN` move · `OK` open / toggle · `BACK` go up one level |
| **Adjust Sliders / Channel Grid** | `LEFT / RIGHT` on **Buzzer Volume** and inside the **11×8 Channel Grid** |

---

## Live USB Screen Mirror & Recorder

Stream your goggles' OLED display over USB-C to a native GPU-accelerated window **plus** an OBS-ready local web dashboard (`http://127.0.0.1:8765`). Automatically keeps the OLED displays awake while connected and restores normal proximity auto-sleep on disconnect (zero overhead when no client is connected).

```sh
python3 tools/g3_mirror.py          # Live 1080p window + Web Dashboard + OLED keep-awake
python3 tools/g3_mirror.py --debug  # Overlay live FPS, Push Hz, Encode ms & Bitrate HUD
```

**Live hotkeys:** `R` start/stop H.264 MP4 recording · `S` save 1080p PNG snapshot · `D` toggle telemetry HUD · `M` switch 1080p ↔ 540p · `Q` quit cleanly.

---

## Under the Hood

<details>
<summary><strong>v9.1 End-to-End 4-Strip Beam-Racing &amp; OLED VSync Genlock Architecture</strong></summary>

Earlier builds buffered whole fields into a 2-slot blocking FIFO, ran single-threaded scalar 4:3 scaling, and polled shared memory at 1 kHz — stacking ~95–110 ms of glass-to-glass latency. **`AnalG3N v9.1`** streamlines all five stages:

1. **Sparrow2 Cortex-M7 Hook (`sdr/s2_ap_hook.c`):** Upgraded the async TX ring from `8 × 32 KiB` (`2.13 ms`/slot) to **`32 × 8 KiB` (`0.533 ms`/slot)** with contiguous multi-slot coalescing (up to `32 KiB` per DWC3 burst + instant `8 KiB` tail drains), zero-wait warm-DMA header emission via continuous `g_warm_mean_abs` tracking, `512`-sample (`33 µs`) DMA polling, and seamless multi-field streaming epochs (`15.2 KiB` G3 / `13.5 KiB` N3, both `<= 16 KiB` ITCM).
2. **Zero-Queue USB3 Baseband Ring (`sdr/s2_sdr_daemon.c`):** Replaced the blocking 2-slot field FIFO (`+25–45 ms` stale queue lag) with a **1 MiB lock-free circular baseband ring** fed live on every `2048 B` (`133 µs`) async USB3 URB completion with sample-accurate wakeups.
3. **4-Strip Quarter-Field Beam-Racing TBC + AArch64 NEON (`sdr/fm_cvbs_demod.c`):** Decodes & blits **quarter-fields (`~5.0 ms` PAL / `~4.17 ms` NTSC, 72 PAL / 60 NTSC lines per strip)** as soon as each quarter hits USB3 — with 2-line top & bottom overlap for seamless 2D PAL comb, sync-height anchoring immune to solid black/white flash frames, fused NEON `vld4q_u32`/`vst3q_u32` 4:3/16:9 band scaling, and automatic 1-field full TBC recovery on DMA pauses.
4. **Cross-Process Futex IPC + 3-Core NEON Quarter-Band Blit (`mods/mods/sdr-view/sdr_view.c`):** Replaces `usleep(1000)` polling with cross-process `SYS_futex` wakeup (`< 30 µs`) and blits **only the dirty quarter-field band** (`90` canvas rows → `270` OLED rows across 3 persistent threads, `~0.65–0.9 ms` per strip!).
5. **Hardware OLED Refresh & VSync Genlock — Capability-Gated for Goggles 3 (`mods/mods/display-hook/display_hook.c`):** Strictly gated to `e3t_zv902` (DJI Goggles 3 dual 100 Hz micro-OLED; completely disabled & hidden on 60 Hz LCD Goggles N3 `e3t_zv300`). Lets you choose **`100HZ GENLOCK`** (phase-locks OLED VSync via factory `±0.25%` VOP micro-steps `0x770`/`0x78d`/`0x775` ~1.6 ms after strip completion), **`100HZ LOW-LAT`** (fixed 100 Hz), or **`60HZ ECO`** (lower OLED power, with 59.94 Hz 1:1 NTSC Genlock via `0x77f`/`0x780`/`0x77d`), and always restores factory stock timing (`0x7db`) on exit back to DJI O4.

```text
Sparrow2 Die (Cortex-M7 AP + L1C + RXDFE2/3 — Volatile RAM, TXDFE Hard-Blocked)
  │  32 × 8 KiB async TX ring + zero-wait warm-DMA header over USB 3.0 (usb0bulk10)
  ▼
E3T ARM64 Linux: /vendor/odji/s2_sdr_daemon (-nostdlib)
  ├── 1 MiB lock-free USB3 baseband ring (live 133 µs URB ingestion)
  ├── Rolling Half-Field Beam-Racing TBC + 3-core NEON demod & 4:3/16:9 band blit
  ├── /tmp/odji-sdr-shm.bin + FUTEX_WAKE (640×360 SHM with dirty_y0..dirty_y1)
  └── /sdcard/DCIM/AnalG3N/AnalG3N_XXXX.avi (real-time Analog MJPEG DVR)
        │
        ▼
dji_glasses (LD_PRELOAD: display_hook + input_guard + sounds + background + libodji_loader)
  ├── mod_display_hook.so     (VSync pre-push + opt-in AG3N USB Screen Mirror + keep-awake)
  ├── mod_sdr_view.so         (FUTEX_WAIT + 3-core NEON dirty-band OLED blit + RF popups)
  ├── mod_analog_menu.so      (AnalG3N 3-column Cascade UI + Night Tint + Log Cleaner)
  ├── mod_input_guard.so      (PLT key/touch isolation + queue drain)
  ├── mod_sounds.so           (granular mute + hardware PWM volume + 6 sound profiles)
  ├── mod_background.so       (home wallpaper & screensaver redirect, 7 OLED wallpapers)
  ├── mod_cal_hide.so         (surgical O4 camera-calibration 15 s auto-hide)
  └── mod_switch_aircraft.so  (native Status -> Switch Aircraft -> "Analog FPV")
```

</details>

<details>
<summary><strong>Repository Layout &amp; Reproducible Build from Source</strong></summary>

| Directory | Contents |
|---|---|
| [`installer/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/installer/README.txt) | Cross-platform One-Click Installer (`v9.0`), prebuilt MIT payload (mods, themes, 7 wallpapers), `build_payload.sh`, and 4-tier recovery menu |
| [`sdr/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/sdr/README.md) | Sparrow2 Cortex-M7 hooks (`s2_ap_hook.c`), freestanding ARM64 `s2_sdr_daemon` + MJPEG DVR, rolling half-field `fm_cvbs_demod`, `/vendor/odji` boot hook, and `die_probe` |
| [`mods/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/mods/README.md) | MIT `LD_PRELOAD` mod loader (`libodji_loader.so`), crash guard, and AnalG3N UI/QoL mods |
| [`tools/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/tools/README.md) | `g3_mirror.py` (USB Screen Mirror & Recorder), DUML, ADB root, and 9-gate `safe-restore` |
| [`findings/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/findings/README.md) | Verified technical notes on Sparrow2 SDR, bootchain/SELinux, display compositor, and firmware matrices |

Rebuild every open-source binary in `installer/payload/` from source (requires `arm-none-eabi-gcc` + Android NDK or Docker):

```sh
./installer/build_payload.sh
```

</details>

---

## Safety, Kill Switch & Uninstall

- **Strictly own hardware & 100% RX-only:** Transmit register space (`TXDFE`) is hard-blocked in the Sparrow2 hook. See [`SECURITY.md`](https://codeberg.org/yi5/AnalG3N/src/branch/main/SECURITY.md).
- **Zero `/system` writes + self-healing watchdog:** If modded `dji_glasses` ever exits unexpectedly, stock DJI UI restarts immediately.
- **Instant kill switch (no `/vendor` write required):**
  ```sh
  adb shell 'touch /data/local/tmp/odji/DISABLED'
  ```
- **Uninstall, Reinstall, or 4-Tier Emergency Stock Restore:**
  ```sh
  ./installer/uninstall.sh   # Interactive menu: [1] Uninstall  [2] Reinstall  [3] 4-Tier Restore  [4] Status
  ```

---

## License & Attribution

All original code and documentation are released under the **MIT License** — see [`LICENSE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/LICENSE) and [`mods/NOTICE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/mods/NOTICE).

**AnalG3N** ([`https://codeberg.org/yi5/AnalG3N`](https://codeberg.org/yi5/AnalG3N)) is derived from **[LAP87/OpenDJI](https://github.com/LAP87/OpenDJI)** (`Copyright (c) 2026 LAP87`, MIT).

"DJI", "Goggles N3", and "Goggles 3" are trademarks of DJI. AnalG3N is an independent open-source project for personally owned hardware and is not affiliated with or endorsed by DJI.
