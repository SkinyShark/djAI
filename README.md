# AnalG3N

> **Yes, we know what you just read.** Relax — it's **Anal**og + **G3** + **N**3.
> We strictly keep `nal` lowercase so your eyes lock onto *Analog* (5.8 GHz CVBS FPV) and not an HR complaint. Your goggles are finally getting native analog video — **please don't make it weird.**

> **Primary Repository & Attribution:** **AnalG3N** is developed primarily on **[Codeberg (`codeberg.org/yi5/AnalG3N`)](https://codeberg.org/yi5/AnalG3N)** (with a mirror on [GitHub](https://github.com/0x796935/AnalG3N)). It is an independent open-source derivative project forked from **[LAP87/OpenDJI](https://github.com/LAP87/OpenDJI)** (MIT-licensed). All original upstream research, Sparrow2 die bringup, DUML/root tooling, and the `odji-mods` loader architecture belong to **[LAP87 / OpenDJI](https://github.com/LAP87/OpenDJI)**. See [`LICENSE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/LICENSE) and [`mods/NOTICE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/mods/NOTICE).

**Open-source, ultra-low-latency internal 5.8 GHz Analog FPV receiver, native cascade UI, Live USB Screen Mirror, and Quality-of-Life (QoL) mod suite for personally owned DJI Goggles 3 (`e3t_zv902`, fw `01.00.1600`) and DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) — built on upstream OpenDJI.**

> **Scope & Safety:** Strictly for **personally owned hardware**, **receive-only** RF operation (`TXDFE` register space is hard-blocked in software), and **interoperability/repair**. No DJI firmware binaries, proprietary tools, keys, or flight logs are included in this repository. See [`SECURITY.md`](https://codeberg.org/yi5/AnalG3N/src/branch/main/SECURITY.md).

---

## What's New in `v9.0` — Complete End-to-End Low-Latency Video Pipeline Rework

Earlier builds captured whole fields into a blocking 2-slot FIFO queue, waited for full-field USB transfers, ran single-threaded scalar 4:3 scaling, and polled shared memory at 1 kHz before doing a single-core full-frame OLED copy — stacking ~95–110 ms of glass-to-glass latency.

In **`AnalG3N v9.0`**, the entire video pipeline from the **Sparrow2 Cortex-M7** all the way to the **1920×1080 OLED DMA-BUF** has been rebuilt for beam-raced low latency:

1. **Sparrow2 Cortex-M7 Hook (`sdr/s2_ap_hook.c`):**
   - Upgraded async USB3 TX ring from `8 × 32 KiB` (`2.13 ms`/slot) to **`32 × 8 KiB` (`0.533 ms`/slot)** with contiguous multi-slot coalescing (up to `32 KiB` per DWC3 burst + instant `8 KiB` tail drains).
   - Continuous `g_warm_mean_abs` tracking eliminates the `2048 B` header probe stall (`0.00 ms` warm-DMA header wait) and streams seamless multi-field epochs with `512`-sample (`33 µs`) DMA polling granularity.
   - Fits comfortably under the 16 KiB ITCM limit (`s2_ap_hook_g3.bin` `15.2 KiB` for G3, `s2_ap_hook.bin` `13.5 KiB` for N3).
2. **Zero-Queue USB3 Baseband Ring (`sdr/s2_sdr_daemon.c`):**
   - Removed the blocking 2-slot field FIFO (`+25–45 ms` stale queue lag) and replaced it with a **1 MiB lock-free circular baseband ring** fed live on every `2048 B` (`133 µs`) async USB3 URB completion, with sample-accurate worker wakeups.
3. **Rolling Half-Field Beam-Racing TBC + AArch64 NEON (`sdr/fm_cvbs_demod.c`):**
   - Decodes & presents **half-fields (`~10 ms` PAL / `~8.3 ms` NTSC)** as soon as the middle/bottom of each field hits USB3, with 2-line context overlap for seamless 2D PAL comb & zero midline artifacts — plus instant automatic recovery across Sparrow2 L1C DMA pauses.
   - Replaced `172,800` scalar integer divisions/frame in the 4:3 scaler with fused AArch64 NEON `vld4q_u32`/`vst3q_u32` band blitting, removed duplicate LM1881 duty scans, cached circular-phase lock parameters (~26× fewer trig evals), parallelized line analysis across 3 cores, and vectorized post-processing in NEON.
4. **Cross-Process Futex IPC + 3-Core NEON Dirty-Band Presenter (`mods/mods/sdr-view/sdr_view.c`):**
   - Replaced `usleep(1000)` polling with cross-process Linux `SYS_futex` wakeup (`< 30 µs` handoff).
   - Persistent 3-thread AArch64 NEON 3× upscaler + write-combining row copy updates **only the dirty half-field band** (`dirty_y0..dirty_y1`) on the 1080p OLED DMA-BUF.

---

## Features & Capabilities

| Area | Status | What Is Included |
|---|---|---|
| **Internal 5.8 GHz Analog VRX + DVR** | Live (G3 `01.00.1600`, N3 `01.00.0900` volatile) | Rolling half-field beam-racing TBC + 2D PAL comb + 3-core AArch64 NEON demod/blit + static-only zero-ghosting TNR (`50 FPS` PAL / `60 FPS` NTSC half-field cadence in **QUALITY COLOR** and **FAST B/W**). 11 bands / 88 channels, 5.8 GHz auto-scanner, 4:3 / 16:9 / zoom, 4-chain diversity, and **built-in SD-card MJPEG-AVI Analog DVR** (`/sdcard/DCIM/AnalG3N/`). |
| **DJI Native Cascade Menu (`mod_analog_menu.so`)** | Live (G3 `01.00.1600`) | Edge-anchored 3-column cascade (`LEFT` or `RIGHT` edge) with pure 4-button navigation (`UP / DOWN / OK / BACK`, plus `LEFT / RIGHT` inline on sliders & 11×8 grid), mixed-case 5×7 OLED font, and full stock-UI input isolation (`mod_input_guard.so` with queue draining). |
| **Live USB Screen Mirror & Recorder (`tools/g3_mirror.py`)** | Live (G3 `01.00.1600`) | Opt-in 1080p/540p USB/TCP (`AG3N`) MJPEG screen mirror with zero idle overhead, **automatic OLED keep-awake** while mirroring off-head, live GPU `ffplay` window + local Web Dashboard (`http://127.0.0.1:8765`, OBS-ready), debug telemetry HUD, PNG snapshots, and H.264 MP4 recording. |
| **Audio Policy, Volume & Sound Packs (`mod_sounds.so`)** | Live (G3 `01.00.1600`) | Independent toggles for **DJI Menu Beeps**, **DJI Warning Tones**, and **AnalG3N Menu Beeps** (+ 1-click Silent Flight Preset), **hardware PWM Volume Slider** (`0%–100%` via `LEFT`/`RIGHT`), and **6 selectable sound profiles** (`STOCK DJI`, `CRISP TICK`, `SOFT CHIME`, `RETRO BLIP`, `STEALTH PIP`, `DJI CHIRP`). |
| **O4 Camera Calibration Auto-Hide (`mod_cal_hide.so`)** | Live (G3 `01.00.1600`) | Defaults to **Auto-Hide (15 s)** after connecting to an O4 air unit (also supports `ALWAYS HIDE` and `SHOW (STOCK)`). Suppresses only the persistent corner flight banner in all languages while preserving the Status page notice and all critical warnings. |
| **Themes, System-Wide Night Tint & Wallpapers** | Live (G3 `01.00.1600`) | 7 hot-reloadable themes including phosphor **Night Green**, optional **System-Wide Stock DJI Night Tint** (exact-idempotent NEON filter tinting stock DJI menus & flight OSD green without touching live O4 video or red alerts), and **7 bundled 1920×1080 minimalistic OLED wallpapers** (`analg3n_topo.jpg`, `analg3n_obsidian.jpg`, `analg3n_night_grid.jpg`, `analg3n_radar.jpg`, `analg3n_carbon.jpg`, `analg3n_horizon.jpg`, `analg3n_topo_clean.jpg`). |
| **Safe Internal Diagnostic Log Cleaner** | Live (G3 `01.00.1600`) | 1-click scanner & cleaner for internal `/blackbox/*`, `/data/tombstones`, and `/data/anr` to clear hidden "not enough storage" flash bloat — hard-blocked from ever touching SD-card footage, `/cali`, `/vendor`, `/system`, configs, or symlinks. |
| **Permanent Boot Integration & 4-Tier Recovery** | Live (macOS / Linux / Windows) | Reboot-persistent `Status -> Switch Aircraft -> Analog FPV` via `/vendor/odji/` + surgical 18-byte `DT_NEEDED` boot hook (`0` `/system` writes, self-healing black-screen watchdog), plus one-click installer & 4-tier emergency stock restore (`installer/`). |

---

## Architecture (Internal Sparrow2 + E3T ↔ AnalG3N UI)

```text
Sparrow2 Die (Cortex-M7 AP + L1C + RXDFE2/3)
  │  Volatile RAM bringup (zero flash writes to Sparrow2):
  │   - L1C Band 4 expanded 5470.5–5969.5 MHz (NF 0x08ec..0x0adf)
  │   - s2_ap_hook_g3.bin (G3) / s2_ap_hook.bin (N3) @ 0x00051000 (TXDFE hard-blocked, 100% RX-only)
  │   - 32 x 8 KiB async TX ring + zero-wait warm-DMA header over usb0bulk10 (USB 3.0)
  ▼
E3T ARM64 Linux: /vendor/odji/s2_sdr_daemon (-nostdlib)
  ├── 1 MiB lock-free USB3 baseband ring (live 133 us URB ingestion, zero field FIFO)
  ├── Rolling Half-Field Beam-Racing TBC + 3-core AArch64 NEON demod & 4:3/16:9 band blit
  ├── reads  /data/local/tmp/odji/analog.cmd       (mode, tune, scan, gain, record-toggle)
  ├── writes /data/local/tmp/odji/analog.status    (signal_db, recording, scan_mask, frames)
  ├── writes /tmp/odji-sdr-shm.bin + FUTEX_WAKE    (640x360 SHM with dirty_y0..dirty_y1)
  └── writes /sdcard/DCIM/AnalG3N/AnalG3N_XXXX.avi (real-time Analog MJPEG DVR)
        │
        ▼
dji_glasses (LD_PRELOAD: display_hook + input_guard + sounds + background + libodji_loader)
  ├── mod_display_hook.so     (VSync-synced pre-push hook + opt-in AG3N USB Screen Mirror + keep-awake)
  ├── mod_input_guard.so      (PLT key/touch isolation + queue drain + 250 ms cooldown)
  ├── mod_sounds.so           (granular mute + hardware PWM volume + 6 sound profiles)
  ├── mod_background.so       (home wallpaper & screensaver redirect, 7 AnalG3N OLED wallpapers)
  ├── mod_cal_hide.so         (surgical O4 camera-calibration 15 s auto-hide capsule filter)
  ├── mod_analog_menu.so      (AnalG3N DJI Native Cascade UI + Night Tint + Log Cleaner)
  ├── mod_sdr_view.so         (FUTEX_WAIT + 3-core NEON dirty-band OLED blit + setup/revert popup)
  └── mod_switch_aircraft.so  (native Status -> Switch Aircraft -> "Analog FPV")
```

---

## Repository Layout

| Directory | Purpose |
|---|---|
| [`installer/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/installer/README.txt) | Cross-platform One-Click **AnalG3N v9.0** Permanent Installer for Goggles 3 (`01.00.1600`), prebuilt MIT payload (mods, themes, 7 OLED wallpapers), `build_payload.sh`, and 4-tier recovery menu |
| [`sdr/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/sdr/README.md) | Internal Sparrow2 SDR stack: Cortex-M7 hooks (`s2_ap_hook.c` for G3 & N3), freestanding ARM64 `s2_sdr_daemon` + MJPEG AVI DVR, rolling half-field `fm_cvbs_demod`, `/vendor/odji` boot hook, `die_probe`, and volatile launcher |
| [`mods/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/mods/README.md) | MIT `LD_PRELOAD` mod loader (`libodji_loader.so`), crash guard, and AnalG3N UI/QoL mods (`analog-menu`, `sdr-view`, `display-hook`, `input-guard`, `sounds`, `background`, `cal-hide`, `switch-aircraft`) |
| [`tools/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/tools/README.md) | Host toolbox including `g3_mirror.py` (1080p Live Screen Mirror & MP4 Recorder), DUML (`tools/duml/`), ADB root (`tools/root/`), and multi-gated partition backup/recovery (`tools/safe-restore/`) |
| [`findings/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/findings/README.md) | Verified technical notes on Sparrow2 SDR, root/SELinux/bootchain, mods/display, and firmware matrices |

---

## Quick Start

### Option A — One-Click Permanent Install (DJI Goggles 3, fw `01.00.1600`)

```sh
# macOS / Linux (or double-click installer/Install_Analog_FPV.command on macOS / installer/install.bat on Windows)
./installer/install.sh
```

**In-goggles usage (no PC needed after install):**
- Power on normally → boots 100% into stock DJI O4 digital mode with all AnalG3N QoL tweaks active.
- **Hold 5D Stick UP (~0.6 s)** anywhere (or press **5D OK** in live Analog view) → opens the **AnalG3N Cascade Menu**:
  - `UP / DOWN`: Move category / row / picker option
  - `OK`: Open submenu / flip toggle / open radio picker / run action
  - `LEFT / RIGHT`: Adjust inline sliders (`BUZZER VOLUME`) and navigate the 11×8 Channel Grid
  - `BACK`: Step back one level (`Picker → Submenu → Rail → Close`)
- Open **Status → Switch Aircraft → `Analog FPV`** to enter live 5.8 GHz analog FPV; select any DJI aircraft (or short-press `BACK` in live Analog view) to return cleanly to stock DJI O4.

**Live Screen Mirror & Recording over USB-C:**
```sh
python3 tools/g3_mirror.py          # Native 1080p window + Web UI (http://127.0.0.1:8765) + OLED keep-awake
python3 tools/g3_mirror.py --debug  # Show live FPS / Push Hz / Encode ms / Bitrate HUD
```

**Uninstall / Reinstall / Emergency Recovery:**
```sh
./installer/uninstall.sh          # Interactive menu: Uninstall / Reinstall / 4-Tier Restore / Status
./installer/build_payload.sh      # Reproducibly rebuild all open-source binaries from source
```

### Option B — Temporary RAM-Only Session (Zero `/vendor` Writes, Goggles 3 & N3)

```sh
./sdr/odji_analog_start.sh        # Deploy to /data/local/tmp/odji/ + launch modded UI live
./sdr/odji_analog_start.sh --stop # Revert RF & restore stock UI (or simply reboot goggles)
```

---

## License & Attribution

Code and documentation are licensed under the **MIT License** — see [`LICENSE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/LICENSE) and [`mods/NOTICE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/mods/NOTICE).

**AnalG3N** ([`https://codeberg.org/yi5/AnalG3N`](https://codeberg.org/yi5/AnalG3N)) is derived from **[LAP87/OpenDJI](https://github.com/LAP87/OpenDJI)** (`Copyright (c) 2026 LAP87`, MIT).

"DJI", "Goggles N3", and "Goggles 3" are trademarks of DJI. AnalG3N is an independent open-source project for personally owned hardware and is not affiliated with or endorsed by DJI.
