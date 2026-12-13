# odji-mods — On-Device Mod Framework for DJI Goggles N3 / Goggles 3

> **Status:** Active MIT-licensed mod framework (`libodji_loader.so` + 7 UI/SDR
> mods) built with Android NDK r27c (API 28, bionic). Zero DJI vendor code or
> binaries are included or redistributed.
>
> Related findings:
> [`../findings/mods-and-ui/mod-framework-and-bionic.md`](../findings/mods-and-ui/mod-framework-and-bionic.md)
> and
> [`../findings/mods-and-ui/display-compositor-and-ui.md`](../findings/mods-and-ui/display-compositor-and-ui.md).

## Why

We want full control over our **own hardware** on our own terms: no accounts,
no device-locked tokens, no proprietary plugins, and no vendor binaries in the
repository. This directory provides the `LD_PRELOAD` loader, crash guard,
mod API, and the on-device UI/SDR companion mods for the internal Sparrow2
analog SDR stack ([`../sdr/README.md`](../sdr/README.md)).

## Design

An `LD_PRELOAD` loader (`libodji_loader.so`) runs inside `dji_glasses`, manages
a boot crash guard and kill switch, and loads opt-in `*.so` mods implementing
`odji_mod_entry()`. Everything here is original MIT code; see `NOTICE` for
pattern attribution.

```text
host PC (Linux/Windows)                       goggles (Android 9, aarch64)
───────────────────────                       ────────────────────────────
mods/host/*.py                                /data/local/tmp/odji/ (or /vendor/)
  ├── install_mods.py    ── adb root ──►        ├── libodji_loader.so
  ├── field_daemon.py                           ├── mods/mod_*.so
  └── mod_toggle.py                             └── DISABLED / frames / loader.log / mods.{list,available}
```

- **Loader (`loader/loader.c`):** constructor → flock crash guard → scan mods
  dir → `dlopen` each `*.so` → `dlsym("odji_mod_entry")` → API version check →
  `init()`. Watchdog marks a boot clean after 30 s; 5 unclean boots inside 120 s
  writes `DISABLED` and reverts to stock.
- **Mod API (`api.h`, `hookkit.h`):** exports `odji_mod_t`, `odji_flag_enabled()`,
  `odji_health_frame()`, and inline-hook helpers.
- **`mods.list` / `mods.available`:** the loader publishes the loaded set
  (`so name version`) and every `.so` plus its enable-marker state. The
  `analog-menu` MODS page toggles `enabled/<so>` markers (self-disable is
  refused) and prompts for a UI restart; the loader applies the new set on
  the next start.
- **Write scope:** `/data/local/tmp/odji/` (zero partition writes; used by
  `sdr/odji_analog_start.sh`) or flat files in `/vendor/` via
  `tools/root/vendor_push.py` when running inside the `dji_services` SELinux
  domain. Never `/system` (dm-verity), never OTP/RPMB.

> **Bionic API 28 constraint:** An `LD_PRELOAD`ed `.so` that references
> `stdio`/`pthread`/`dirent` symbols can deadlock `dji_glasses` at startup
> (`futex_wait`). Keep early byte-stream hooks 100% syscall-based.

## Layout

```text
mods/
├── README.md              This file
├── LICENSE                MIT license
├── NOTICE                 Pattern attribution (no third-party code copied)
├── api.h                  Mod API (odji_mod_t, flag toggles, render health)
├── hookkit.h              AArch64 inline hook helpers
├── Makefile               Cross-build (NDK r27c) + host tests
├── Dockerfile             NDK r27c API 28 builder image
├── loader/                LD_PRELOAD loader + host unit tests
├── mods/                  Active UI/SDR mods
│   ├── analog-menu/       ODJI settings UI (v0.4.0: DIGITAL<->ANALOG, 11x8 band grid, sounds, backgrounds, themes)
│   ├── sdr-view/          Companion live RF spectrum / waterfall / FM video canvas overlay
│   ├── display-hook/      Pass-through interposition & repush for duss_hal_display_push_frame
│   ├── menu-inject/       Injects native "ODJI" row into DJI's left sidebar (fw 0900)
│   ├── input-guard/       Mutes EwBspKey/TouchEventProcess (PLT) while overlay is open
│   ├── sounds/            Mutable buzzer policy (off / UI-only / all) via buzzer_* interposition
│   └── background/        Home background + screensaver from /data/local/tmp/odji/bg
└── host/                  Host-side Python helpers
    ├── install_mods.py    Read-only --probe + guarded installer (--yes --i-own-this-device)
    ├── field_daemon.py    Host-side auto-injection, render watchdog, and --dim powersave
    ├── background.py      Prepare/push 1920x1080 home + 2304x1080 idle pictures
    ├── mod_toggle.py      Per-mod enabled/<so> marker CLI
    ├── menu_actions.py    Host poller/trigger for menu.cmd
    └── test_field_health.py Offline unit tests for field_daemon health parsing
```

`display-hook`, `sounds`, `background` and `input-guard` interpose host
symbols, so `install_mods.py` adds them to `LD_PRELOAD` (`INTERPOSING_MODS`) as
well as the loader's scan directory. `analog-menu` creates/removes
`/data/local/tmp/odji/overlay-on` with its panel, which is the switch
`input-guard` uses to mute the stock EW input path.

## Per-Mod Enable Markers & Runtime Flags

- If `/data/local/tmp/odji/enabled/` exists, the loader only loads mods with a
  matching marker file (`enabled/mod_analog_menu.so`). Manage with
  `python3 mods/host/mod_toggle.py --list|--enable|--disable`.
- Runtime flags (`rt-*` under `/data/local/tmp/odji/`) are cleared by the loader
  at init; persistent flags (`<mod-id>`) survive reboots; `DISABLED` disables
  everything.

## Render Health

Producers call `odji_health_frame()`. The loader writes `<state>/frames`
(`frames=<n> health=<0|1>`) every second and refuses to mark a boot clean until
frames are flowing when a producer is active. `field_daemon.py` monitors the
same file and falls back to stock UI on a black-screen boot.

## Build & Test

Cross-build for aarch64 against **bionic** (API 28):

```sh
cd mods
make docker        # builds NDK r27c Docker image and outputs .so files to mods/build/
# or with NDK on PATH:
make               # uses aarch64-linux-android28-clang
```

Host-only syntax checks and unit tests (no device or NDK required):

```sh
cd mods
make check-host
make test-host
```

## Install & Recovery

```sh
python3 mods/host/install_mods.py --probe
python3 mods/host/install_mods.py --dev-root /data/local/tmp/odji --yes --i-own-this-device
```

Or use the one-command internal SDR + UI launcher:

```sh
./sdr/odji_analog_start.sh
./sdr/odji_analog_start.sh --stop   # restore stock 2ca3:1020
```

Kill switch: `adb shell 'touch /data/local/tmp/odji/DISABLED'` + restart UI, or
power-cycle the goggles. See [`../SECURITY.md`](../SECURITY.md) for safety rules.
