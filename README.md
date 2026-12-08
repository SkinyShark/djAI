<!-- namesake-heads-up -->
> [!NOTE]
> **Want your goggles' video on a PC / in OBS?** There's a separate, unrelated project with the same name for that: **[LeZed97/OpenG3](https://github.com/LeZed97/OpenG3)** — a DJI Goggles 3 desktop suite for mirroring and live-broadcasting goggle content to a PC and OBS. Different project, same name.

---

# OpenDJI-Analog

> **Fork Notice:** This repository ([`codeberg.org/yi5/OpenDJI-Analog`](https://codeberg.org/yi5/OpenDJI-Analog)) is an open-source fork of **[LAP87/OpenDJI](https://github.com/LAP87/OpenDJI)** (MIT-licensed). All original upstream research, Sparrow2 die bringup, DUML/root tooling, and `odji-mods` framework credit belongs to [LAP87](https://github.com/LAP87/OpenDJI). This fork builds on upstream `OpenDJI` with Goggles 3 `v8.0` real-time 37–45 FPS analog FPV, native `Status -> Switch Aircraft -> Analog FPV` integration, the redesigned 2-tab glassmorphic Quick HUD, `/vendor/odji` boot persistence, and a cross-platform one-click installer with 4-tier recovery.

**Open-source research, ADB root tooling, on-device UI mod framework, and internal Sparrow2 5.8 GHz SDR stack for personally owned DJI Goggles N3 (`ZV300`) and Goggles 3 (`ZV902`).**

> **Scope & Safety:** Strictly for **personally owned hardware**, **receive-only** RF operation (TXDFE register space is hard-blocked in software), and **interoperability/repair**. No DJI firmware binaries, proprietary tools, keys, or flight logs are included in this repository. See [`SECURITY.md`](SECURITY.md).

---

## Headline Breakthroughs

| Area | Status | What Is Solved |
|---|---|---|
| **Sparrow2 Radio Die Opened (Retail)** | ✅ Live (N3 `0900` & G3 `1400`) | `gpio0` pulse → BootROM `2ca3:0040` → `usbfs`-only `brload` → Little Kernel `18d1:d00d` (`eagle-fpga`), interactive `/dev/ttyS1` console (`20` cmds), and **all 6 die images decrypted to plaintext** on both N3 and G3. |
| **Internal 5.8 GHz SDR & 2×2 MIMO I/Q** | ✅ Live (N3 `0900` & G3 `1400`) | Volatile Cortex-M7 AP hook (`s2_ap_hook.c` @ `0x00051000`, `s2_ap_hook.bin` / `s2_ap_hook_g3.bin`) opens `usb0bulk10` (`27.37 MB/s` N3 / `27.47 MB/s` G3 USB 3.0), captures live **`15.36 / 30.72 / 61.44 MSPS`** I/Q from `RXDFE2/3`, locks Raceband R1–R8 (`92–163 ms` G3), and expands Band 4 to **`5470.5–5969.5 MHz`**. |
| **Live Analog FPV (v8.0) & Permanent Source Switch** | ✅ Live (G3 `01.00.1600`) | Real-time full-field TBC + 2D PAL comb + AArch64 NEON demod + static-only zero-ghosting TNR + overlapped USB3/warm-DMA Cortex-M7 Thumb-2 FM loop (`~37 FPS` PAL / `~44 FPS` NTSC in **QUALITY COLOR**; `~43–45 FPS` PAL / `~52–55 FPS` NTSC in **FAST B/W**, `0` overruns). Reboot-persistent **"Analog FPV"** entry inside native `Status -> Switch Aircraft` via `/vendor/odji/` + 18-byte `DT_NEEDED` boot hook (`0` `/system` writes, `0` SELinux AVC denials, self-healing watchdog). |
| **One-Click Installer & 4-Tier Recovery (`installer/`)** | ✅ Live (macOS / Linux / Windows) | Cross-platform [`installer/`](installer/README.txt) waits for USB-C/OTG or ADB, verifies firmware, enables session ADB root via DUML, backs up stock `/vendor/lib64/gps.default.so`, runs a live `dlopen()` pre-flight check before patching, and includes an interactive `[1] Uninstall` / `[2] Reinstall` / `[3] Emergency Backup Restore` (with bit-exact 18-byte inverse reconstruction) / `[4] Status` menu. |
| **Live SDR Daemon & UI Bridge** | ✅ Live (N3 & G3) | Static ARM64 `s2_sdr_daemon` (zero libc/libm) integrates `fm_cvbs_demod.c`, runs a 47/67-channel 5.8 GHz scanner, `<100 ms` `DIGITAL ↔ ANALOG` switch (`CMD_RESTORE_DIGITAL`), `25.52 MB/s` `CMD_IQ_STREAM_RAW`, full-field `CMD_IQ_FIELD_FM`, and live over-the-air 5.8 GHz PAL/NTSC analog FPV decoding directly on G3. |
| **ADB Root on N3 & G3** | ✅ Live | N3 `fw 0900`: `dji_blackbox` `19/31` RCE + `sys_perf` / host auto-root (`u:r:su:s0`). G3 `fw 1400`: `adb_enable.py` (`07/60..65`). |
| **Safe Partition Backup & Die Rescue** | ⚠️ Selftest Pass | 9-gate `safe_restore.py` (`backup` / `verify` / `restore`) and BootROM → LK `rescue_die.py`. |
| **On-Device Mod Framework (`mods/`)** | ✅ / ⚠️ Host | MIT `LD_PRELOAD` loader with `flock` crash guard, `analog-menu` v0.3.0, `sdr-view`, `menu-inject`, `display-hook`, `input-guard`. |

---

## Architecture (100% Internal Sparrow2 + E3T ↔ ODJI UI)

```text
Sparrow2 Die (Cortex-M7 AP + L1C + RXDFE2/3)
  │  Volatile LK bringup (sdr/s2_ap_bringup.py):
  │   - L1C Band 4 expanded 5470.5–5969.5 MHz (NF 0x08ec..0x0adf)
  │   - s2_ap_hook.bin @ 0x00051000 (MPU R12 SHARERAM RW, TXDFE blocked)
  │   - usb0bulk10 (2ca3:1020 iface 10, ep 0x0b/0x8b, USB 3.0 5000 Mbps)
  ▼
E3T ARM64 Linux: /data/local/tmp/s2_sdr_daemon (-nostdlib)
  ├── reads  /data/local/tmp/odji/menu.cmd       ("analog" / "close")
  ├── reads  /data/local/tmp/odji/analog.cmd     (set-mode, search, capture)
  ├── writes /data/local/tmp/odji/analog.status  (signal_db, temp_c, scan_mask)
  └── writes /data/local/tmp/odji/sdr-canvas.bin (640x360 ARGB FFT + waterfall)
        │
        ▼
dji_glasses (libodji_loader.so → /data/local/tmp/odji/mods/)
  ├── mod_display_hook.so   (duss_hal_display_push_frame interposition + repush)
  ├── mod_menu_inject.so    (injects "ODJI" row into stock sidebar)
  ├── mod_analog_menu.so    (v0.3.0 settings menu: DIGITAL<->ANALOG, 11x8 grid, themes)
  ├── mod_sdr_view.so       (blits sdr-canvas.bin 2x @ 1280x720 + BACK long-press)
  └── mod_input_guard.so    (mutes stock EW input while overlay is active)
```

---

## Repository Layout

| Directory | Purpose |
|---|---|
| [`installer/`](installer/README.txt) | Cross-platform One-Click Goggles 3 `v8.0` Permanent Analog FPV installer, prebuilt MIT open-source payload, reproducible `build_payload.sh`, and 4-tier recovery/reinstall menu |
| [`sdr/`](sdr/README.md) | Internal Sparrow2 SDR stack: Cortex-M7 hook, ARM64 `s2_sdr_daemon`, freestanding `fm_cvbs_demod`, `/vendor/odji` boot hook, `usbfs`-only `die_probe`, LK dumper, and launcher |
| [`mods/`](mods/README.md) | MIT `LD_PRELOAD` mod loader, crash guard, UI/SDR companion mods (`analog-menu`, `sdr-view`, `display-hook`, `menu-inject`, `input-guard`), and host tools |
| [`tools/`](tools/README.md) | Lean host toolbox for DUML protocol (`tools/duml/`), N3/G3 ADB root & die status (`tools/root/`), and multi-gated partition backup/recovery (`tools/safe-restore/`) |
| [`findings/`](findings/README.md) | Synthesized, verified technical findings on Sparrow2 SDR, root/SELinux/bootchain, mods/display, DUML/DUSS, and firmware matrices |

---

## Quick Start

### Option A — One-Click Permanent Analog FPV on DJI Goggles 3 (v8.0)

Target: **DJI Goggles 3 (`e3t_zv902`), Firmware `01.00.1600` (`10.00.67.17`)** — update via DJI Assistant 2 first if on an older build.

```sh
# macOS / Linux (or double-click installer/Install_Analog_FPV.command on macOS / installer/install.bat on Windows)
./installer/install.sh
```

What happens automatically:
1. Waits for USB-C / OTG connection (DUML `2ca3:0020` or active ADB) and verifies firmware compatibility.
2. Enables session ADB root via DUML (`0x1b/07/60..6f`) and backs up stock `/vendor/lib64/gps.default.so` locally (`installer/backups/`) and on-device.
3. Stages the open-source `v8.0` stack into `/vendor/odji/` (**zero `/system` writes**), verifies every MD5 + SELinux context (`u:object_r:vendor_file:s0`), runs a live `dlopen()` pre-flight test before installing the surgical 18-byte `/vendor/odji/b.so` hook, and launches the UI live.

**In-goggles usage (no PC needed after install):**
- Power on normally → boots 100% into stock DJI O4 digital mode.
- Open **Status → Switch Aircraft → `Analog FPV`** to switch seamlessly to internal 5.8 GHz analog FPV.
- Press the **5D button** in analog video for the live quick drawer (Band/Channel, `QUALITY COLOR` / `FAST B/W` / `RAW CLR`, `4:3` / `16:9`, PAL/NTSC, Antenna, Gain, Auto-Scan).
- Select any DJI aircraft (or reboot) to return cleanly to 100% stock DJI O4.

**Uninstall / Reinstall / Emergency Recovery:**
```sh
# Opens interactive menu: [1] Uninstall, [2] Reinstall/Repair, [3] 4-Tier Backup Restore, [4] Status
./installer/uninstall.sh

# Or rebuild every open-source binary in installer/payload/ directly from source:
./installer/build_payload.sh
```

### Option B — Manual Build & Volatile Session Bringup (N3 & G3)

### 1. ADB Root

- **Goggles N3 (`fw 01.00.0900`):**
  ```sh
  # Probe the blackbox RCE handler (dry-run first, then --send --yes)
  python3 tools/duml/exp_blackbox_rce.py --probe --send --yes

  # Enable ADB root session (or run tools/root/n3_auto_root.sh on Linux host)
  python3 tools/duml/exp_blackbox_rce.py --cmd "foo;sh /data/dji/boot-adb.sh" --send --yes
  ```
- **Goggles 3 (`fw 01.00.1400`):**
  ```sh
  python3 tools/root/adb_enable.py --send --yes
  ```

### 2. Back Up Your Partitions First (Read-Only)

Before modifying anything, take a double-verified SHA-256 backup of all partitions (see [`tools/safe-restore/README.md`](tools/safe-restore/README.md)):

```sh
python3 tools/safe-restore/safe_restore.py backup --out ~/goggles-backup
```

### 3. Build & Launch the Internal Sparrow2 SDR Stack

`sdr/s2_ap_bringup.py` and `sdr/sparrow2_lk_dump.py` auto-detect both **Goggles N3 (`e3t_zv300`)** and **Goggles 3 (`e3t_zv902`)**, and run on both Linux and Windows (`libusb-win32` + WSL2 toolchain).

```sh
# 1. Cross-compile Sparrow2 Cortex-M7 hooks (N3 + G3) + ARM64 daemon + usbfs die_probe
./sdr/build.sh

# 2. Cross-compile UI/SDR mods via Android NDK r27c Docker image
make -C mods docker

# 3. Volatile bringup + deploy to /data/local/tmp/odji/ + 47-ch scan
./sdr/odji_analog_start.sh

# 4. Restore 100% stock Sparrow2 anytime (zero persistent flash writes)
./sdr/odji_analog_start.sh --stop
```

---

## License & Legal Notice

Code and documentation are licensed under the **MIT License** — see [`LICENSE`](LICENSE) (and [`mods/NOTICE`](mods/NOTICE) for pattern attributions).

"DJI", "Goggles N3", and "Goggles 3" are trademarks of DJI. This project is independent research conducted strictly on personally owned hardware for interoperability and repair, and is not affiliated with or endorsed by DJI.

---

## Contributing

Pull requests need to be original work (or derived from public documentation), rebased on `main`, with the required `test` check green. What is accepted and what is not is spelled out in [`CONTRIBUTING.md`](CONTRIBUTING.md).
