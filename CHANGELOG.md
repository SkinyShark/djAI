# Changelog

## v9.1 (4-Strip Quarter-Field Beam-Racing & G3-Gated OLED 100 Hz / VSync Genlock)

- **4-Strip Quarter-Field Beam-Racing (`sdr/fm_cvbs_demod.{c,h}`, `sdr/s2_sdr_daemon.c`, `mods/mods/sdr-view/sdr_view.c`):**
  - Generalized `fm_cvbs_decode_strip_tbc_i8()` to support **4-strip quarter-field decoding** (`72` PAL / `60` NTSC lines per strip → `~5.0 ms` PAL / `~4.17 ms` NTSC RF wait instead of `~10.0 ms` / `~8.34 ms`), with 2-line top & bottom overlap for zero-seam 2D PAL comb & vertical post-processing (`33.65 dB` vs full-field TBC, bit-exact 4-band canvas & OLED blitting).
  - Anchored strip sync-slicing threshold to measured per-line back-porch & sync height (`tbc_frame_blank - 0.37 * tbc_frame_sync_h`) so solid-black or solid-white quarter-strips (night scenes / flash latency tests) stay rock-solid locked.
  - Updated `s2_sdr_daemon` & `mod_sdr_view` to stream and 3-core NEON-blit quarter-height (`90` canvas / `270` OLED) dirty bands (`~0.65–0.9 ms` per strip!) and tag SHM flags with live `NTSC` + `field_end` markers.
- **Hardware Capability-Gated OLED Refresh & VSync Genlock (`mods/mods/display-hook/display_hook.c`, `mods/mods/analog-menu/analog_menu.c`):**
  - Strictly gated to **DJI Goggles 3 (`e3t_zv902`)** dual 100 Hz micro-OLED panels (`odji_display_hook_has_100hz()`); **DJI Goggles N3 (`e3t_zv300`)** 60 Hz LCD hardware is explicitly excluded (never issues VOP timing ioctls and hides the `OLED REFRESH` row from the Cascade Menu!).
  - Added **`OLED REFRESH`** setting in `ANALOG FPV` (G3 only): **`100HZ GENLOCK`** (default: phase-locks OLED VSync ~1.6 ms after strip completion using live-verified factory VOP micro-steps `0x770` / `0x78d` / `0x775` for PAL), **`100HZ LOW-LAT`** (fixed `100.00 Hz`), and **`60HZ ECO`** (lower OLED power usage, with `59.94 Hz` 1:1 NTSC Genlock via `0x77f` / `0x780` / `0x77d` and `60.00 Hz` `0x796` for PAL).
  - Saves factory idle timing (`0x7db`) on Analog entry and automatically restores it on exit back to stock DJI O4 or shutdown; runs VSync monitoring on a dedicated zero-idle-CPU background worker thread so live video blitting is never blocked.

## v9.0 (AnalG3N Rebrand & End-to-End Low-Latency Video Pipeline Rework)

- **Rebrand to `AnalG3N` (**Anal**og + **G3** + **N**3):**
  - Rebranded UI, mixed-case 5×7 OLED bitmap fonts (added full lowercase `'a'..'z'` glyphs across `analog_menu.c`, `sdr_view.c`, and `s2_sdr_daemon.c` so `AnalG3N` always renders in mixed case), 7 OLED wallpapers (`analg3n_*.jpg`), Analog DVR output (`/sdcard/DCIM/AnalG3N/AnalG3N_XXXX.avi`), `tools/g3_mirror.py` (`AG3N` mirror protocol + OLED keep-awake), installer (`v9.0`), and repository links to [`https://codeberg.org/yi5/AnalG3N`](https://codeberg.org/yi5/AnalG3N).
- **Complete end-to-end low-latency video processing rework (Sparrow2 M7 → USB3 → `s2_sdr_daemon` → `fm_cvbs_demod` → `mod_sdr_view`):**
  - **Sparrow2 Cortex-M7 (`sdr/s2_ap_hook.c`):** Replaced `8 × 32 KiB` (`2.13 ms`/slot) async TX ring with **`32 × 8 KiB` (`0.533 ms`/slot)** + contiguous multi-slot coalescing (up to `32 KiB` per DWC3 transfer), added zero-wait warm-DMA header emission via continuous `g_warm_mean_abs` tracking, lowered DMA polling granularity to `512` samples (`33 µs`), and enabled multi-field streaming epochs (`s2_ap_hook_g3.bin`: `15,583 B <= 16 KiB`; `s2_ap_hook.bin`: `13,815 B`).
  - **Rolling Half-Field Beam-Racing TBC & AArch64 NEON demod (`sdr/fm_cvbs_demod.{c,h}`):** Added `fm_cvbs_decode_slice_tbc_i8()` for seamless top/bottom half-field beam-racing (`~10 ms` PAL / `~8.3 ms` NTSC per slice, automatic 6 ms DMA-pause dropout recovery), replaced 172,800 scalar divisions/frame in the 4:3 scaler with fused AArch64 NEON `vld4q_u32`/`vst3q_u32` band blitting (`fm_cvbs_blit_band_640x360_aspect`), removed duplicate LM1881 duty scans, cached circular-phase lock parameters (~26× fewer trig evals), parallelized line analysis across 3 cores, and vectorized `tbc_pp_chaos_slice()` in NEON.
  - **Zero-queue USB3 streaming daemon (`sdr/s2_sdr_daemon.c`):** Eliminated the 2-slot blocking field FIFO (`+25–45 ms` stale queue latency) in favor of a **1 MiB lock-free circular baseband ring** fed live on every `2048 B` (`133 µs`) async USB3 URB completion with sample-accurate wakeups and cross-process `SYS_futex(FUTEX_WAKE)` notifications to `mod_sdr_view`.
  - **3-Core NEON dirty-band OLED presenter (`mods/mods/sdr-view/sdr_view.c`):** Replaced `usleep(1000)` polling with cross-process `SYS_futex(FUTEX_WAIT)` (`< 30 µs` wakeup), added 64-byte ABI-compatible `dirty_y0`/`dirty_y1` SHM fields, and parallelized the 3× NEON upscale + write-combining DMA-BUF blit across 3 persistent threads restricted to only the active dirty half-field band.

## v8.0–v8.2 (Goggles 3 Permanent Analog FPV, QoL Suite, Screen Mirror & One-Click Installer)

- **Goggles 3 `v8.0` real-time Analog FPV stack (`e3t_zv902`, fw `01.00.1600`):**
  - **Cortex-M7 overlapped USB3 TX + warm DMA + zero-spill Thumb-2 loop (`sdr/s2_ap_hook.c`):** Added zero-wait-state 6×6 ITCM atan2 LUT (`sdr/atan2_6x6_itcm.h`), hand-scheduled `m7_fm_loop4_asm`, continuous warm RXDFE DMA, and overlapped bulk TX (`s2_ap_hook_g3.bin` `15,996 B <= 16 KB`, `0` overruns).
  - **Global full-field TBC + AArch64 NEON demod + static-only zero-ghosting TNR (`sdr/fm_cvbs_demod.{c,h}`, `sdr/s2_sdr_daemon.c`):** Added full-field time-base correction, 2D PAL delay comb, coherent frame burst lock, selective 2D median dropout concealment, RF-blip luma calmer, `QUALITY COLOR` / `FAST B/W` / `RAW CLR` modes, and `4:3` / `16:9` aspect switching. Live G3 benchmarks: `~37 FPS` PAL / `~44 FPS` NTSC (`QUALITY COLOR`) and `~43–45 FPS` PAL / `~52–55 FPS` NTSC (`FAST B/W`).
  - **Native UI & Switch Aircraft integration (`mods/`):** Added `mod_switch_aircraft.so` (`Status -> Switch Aircraft -> "Analog FPV"`), full-screen 3× NEON video blit + modal RF popups in `mod_sdr_view.so`, mutex-protected SDR pre-push slot in `mod_display_hook.so`, 7-row live quick drawer in `mod_analog_menu.so`, and 4-flag + 5-arg GOT/PLT input suppression in `mod_input_guard.so`.
  - **Reboot-persistent `/vendor/odji/` boot hook (`sdr/odji_boot.{c,sh}`, `sdr/odji_uninstall.sh`, `sdr/test_dlopen_gps.c`):** Freestanding `-nostdlib` AArch64 boot trigger (`b.so`, `4,048 B`, zero `DT_NEEDED`) hooked via a single reversible 18-byte `DT_NEEDED` slot in `/vendor/lib64/gps.default.so` (`0` `/system` writes, `0` SELinux AVC denials in `u:r:dji_services:s0`, self-healing black-screen watchdog).
  - **Cross-platform One-Click Installer & 4-Tier Recovery (`installer/`):** Automated USB-C/OTG detection, DUML firmware check + ADB root activation, stock backup, live `dlopen()` pre-flight verification, reproducible `build_payload.sh`, prebuilt MIT open-source payload, and interactive `[1] Uninstall` / `[2] Reinstall/Repair` / `[3] 4-Tier Emergency Backup Restore` (including bit-exact 18-byte inverse reconstruction) / `[4] Status` menu.
- **Multi-route analog RX with antenna diversity and combine:** `analog_routes.c/.h` select route and antenna per band, scan candidates and match them against the measured signal; the daemon uses the same table for its 5.8 GHz analog path. `fm_s8_ap.h` adds the FM-S8 phase LUT (max error 1.07 codes). Host tests: `analog_routes` and `FM-S8 AP` both pass; `analog_matrix.sh` measures the route/antenna matrix on hardware and writes the CSVs under `findings/sdr/`.
- **`odji-mods` control plane:** `mods/host/odji_ctl.py` and `odji_tui.py` drive a 21-mod manifest (`mods/manifest.toml`) with risk level, device applicability, dependencies and host helpers; commands cover list/status/doctor/enable/disable/install/uninstall/start/stop/apply/logs/adapters plus persistence install. 19 offline tests run against a fake adb device.
- **Firmware census:** `findings/sdr/sparrow2-firmware-map.md` (core image census, memory map, per-core module inventory, L1C band table, TXDFE register interface, `pwr.bin` decoding, IPC queues) and `findings/sdr/sparrow2-g3-live-surface-scan.md` (live G3 census: on-unit images vs offline corpus, `SDRH` blobs, host SoC and partitions, efuse window behaviour, LK console/fastboot surface).

- **Offline analysis of Goggles 3 Sparrow2 radio firmware containers (TBIE family):**
  - Documented the full `IM*H` v2 scheme end-to-end: per-file `scramble_key_encrypted` unwrap, payload AES-128-CTR (zero nonce, big-endian counter, single cipher across chunks), self-verification via `plain_cksum` + SHA-256 `payload_digest` — G3 `1400` radio set passes 5/5 images / 7 chunks.
  - Key hierarchy as visible in the headers: fourcc family tag, product-generation tag, per-file content key. G3 and N3 builds carry different generation tags for checksum-identical plaintext (controlled comparison on the `scp` image).
  - Plaintext inventory of the G3 `1400` radio firmware (`ap`, `cp`+`CP2`, `dsp`, `l1c`+`L1C2`, `scp`) — including the first Sparrow2 SCP firmware image — enabling G3↔N3 radio diffs and offline analysis of future G3 releases (RX-side, static).
  - Release lineage inventory (`01.00.0029`–`1300`): 236 unique radio images across 7 releases, including per-release radio `bootloader` (LK stage); each vendor image retains up to ~10 radio-firmware generations.
- **Live over-the-air analog FPV video decode on DJI Goggles 3 (`5805 MHz` A4 NTSC):**
  - Integrated `sdr/fm_cvbs_demod.c` into freestanding static ARM64 `sdr/s2_sdr_daemon.c` (`105,768 B`, zero libc/libm), automatically rendering decoded 640×360 NTSC/PAL video into `sdr-canvas.bin` when H-sync locks (falling back to FFT/waterfall otherwise).
  - Calibrated `fm_cvbs_demod.c` for real over-the-air VTX signals (`hsync_locked`/`missed_hsync` PLL acquisition gate, `0.5*(sync_avg + blank_avg)` plateau midpoint slicing, burst color-killer window `0.014..0.16`); host suite passes (`25.02 dB` PSNR @ `242 fps`, `ALL PASS`).
  - Live-verified `CMD_IQ_STREAM_RAW` (`cmd=13`) at **`25.52 MB/s`** (`8 MiB` in `313.5 ms`), added 35 ms post-lock RFIC settle delay in `tune_5g_sync()`, documented G3 4-chain `RXDFE0..3` 5.8 GHz reception, `bw=4` 2-ant ZOH vs 1-ant packing, and O4 idle `~51 ms ON / 60 ms OFF` duty cycle.
- **Goggles 3 (`e3t_zv902`, fw `01.00.1400`, build `32055`) full live Sparrow2 SDR support:**
  - Added `-DTARGET_G3_1400` build (`s2_ap_hook_g3.bin`), G3 AP/L1C symbol & Band 4 (`5470.5–5969.5 MHz`) patches, auto-detection in `sdr/s2_ap_bringup.py` & `sdr/sparrow2_lk_dump.py`, and target-agnostic `CMD_RESTORE_DIGITAL` (`cmd=14`) in `s2_ap_hook.c` / `s2_sdr_daemon.c`.
  - Fixed Windows `libusb-win32` `MI_04` endpoint selection (`tools/root/adb_enable.py`, `tools/duml/duml/transport.py`) and cross-platform `LkConsole` in `sdr/sparrow2_lk_dump.py`.
  - Verified live on G3 from Windows + WSL2: `27.47 MB/s` USB 3.0 bench, `92–163 ms` R1/R4/R8 lock, `15.36`/`30.72 MSPS` `RXDFE2/3` I/Q capture, 47-ch scan, `OSDR` canvas, and `<100 ms` digital restore.
- **Repository cleanup & English standardization:**
  - Promoted the Sparrow2 SDR stack to top-level [`sdr/`](sdr/README.md).
  - Distilled ~225 research notes into 20 authoritative English documents under [`findings/`](findings/README.md).
  - Pruned unused/one-off scripts, precompiled binaries, internal handoff/agent files, and raw flight logs; kept only ADB root, `safe-restore`, `duml`, and the active UI/SDR mod stack.
- **Sparrow2 L1C / RXDFE & FM-CVBS demodulator:**
  - Decoded L1C `bw_code -> MSPS` table (`0x47670`), `RXDFE_DUMP_CTRL` (`0x71202e64`), and `g_link_ctx` (`0x20052a18`).
  - Added zero-copy `CMD_IQ_STREAM_RAW` (`cmd=13`) in `sdr/s2_ap_hook.c`.
  - Added freestanding NTSC/PAL FM-CVBS demodulator (`sdr/fm_cvbs_demod.c`, host-verified up to `24.96 dB` PSNR / `169.1 fps` @ `15.36 MSPS` and `411.0 fps` @ `7.68 MSPS`).

## v0.1.0 (2026-12-06)

- **Sparrow2 radio die opened on retail N3 (`fw 01.00.0900`):**
  - `gpio0` reset → BootROM `2ca3:0040` → `usbfs`-only `die_probe` `brload` → LK `18d1:d00d` (`eagle-fpga`) and `/dev/ttyS1` interactive console.
  - All 6 Sparrow2 firmware images (`lk`, `scp`, `dsp`, `l1c`, `cp`, `ap`) decrypted live to plaintext (`1.77 MB`).
  - Volatile AP hook (`usb0bulk10`, up to `27.37 MB/s`), `15.36/30.72/61.44 MSPS` 2×2 MIMO `RXDFE2/3` I/Q capture, and Band 4 expansion (`5470.5–5969.5 MHz`).
  - `s2_sdr_daemon` 47-channel 5.8 GHz scanner, `<100 ms` `DIGITAL <-> ANALOG` switch, and `mod_sdr_view.so` / `mod_analog_menu.so` v0.3.0 UI bridge.
- **Root & safe-restore tooling:**
  - N3 `fw 0900` `dji_blackbox` `19/31` RCE client, `sys_perf` hook armer, and G3 `fw 1400` session ADB enabler.
  - 9-gate `safe_restore.py` and `rescue_die.py`.
- **MIT `odji-mods` framework:**
  - `libodji_loader.so` (`flock` crash guard, render health) + `analog-menu`, `sdr-view`, `display-hook`, `menu-inject`, `input-guard`.
