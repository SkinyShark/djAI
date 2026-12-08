========================================================================
  AnalG3N — DJI Goggles 3 Analog FPV & QoL Suite Installer (v9.0)
  Primary Repo : https://codeberg.org/yi5/AnalG3N
  Based on OpenDJI (https://github.com/LAP87/OpenDJI, MIT License)
========================================================================

BEFORE YOU START (Firmware Requirement):
  - Target device : DJI Goggles 3 (e3t_zv902), Firmware 01.00.1600 (10.00.67.17)
  - If your goggles are on an older firmware, update them FIRST via
    "DJI Assistant 2 (Consumer Drones Series)" to 01.00.1600. (This package
    intentionally includes ZERO proprietary DJI firmware images.)
  - The installer verifies firmware compatibility both before rooting (DUML)
    and over ADB, and aborts safely on mismatch.
  - Note on SELinux (how the /vendor write actually works): Android 9 Enforcing
    lets u:r:su:s0 remount /vendor rw but a neverallow blocks su from writing
    vendor_file, and the SELinux enforce node is policy-gated shut even to root su
    (so `su` itself CANNOT flip to Permissive). The install writes /vendor the
    simple way — su cp/mkdir/chcon/mv — which only succeeds when SELinux is
    PERMISSIVE. Permissive is set by toolya (grom-labs) via a /dev/mem devmem write
    over the goggles' ADB USB interface. Because toolya claims that USB interface
    directly, the adb server must release it first, so the sequence is:
        adb kill-server  ->  toolya selinux permissive --yes  ->  adb start-server
    Permissive is a volatile kernel flag (resets on reboot) but persists for the
    session, so once set, su can write vendor_file for the rest of that boot.

    The installer does this automatically in its /vendor pre-flight: it enables
    ADB root, finds su cannot write (Enforcing), runs the kill-server/toolya/
    start-server sequence above, re-checks, and then installs via su. Requirements:
      * toolya must be findable: on PATH, or set ODJI_TOOLYA=/path/to/toolya
        (auto-searched under ~/coding/*/toolya/target/release/toolya and ~/.cargo/bin).
        Get it from grom-labs (https://toolya.dev) — AGPL-3.0, built separately; this
        repo intentionally does not vendor its binary.
      * Close DJI Assistant 2 and any other adb client, so toolya can claim USB.
    Permissive resets on reboot, so re-run the installer (which re-applies it) after
    any power cycle. If the goggles are stuck in acm,adb mode with no OTG menu entry
    (after a prior adb-enable), run `--recover` and physically power-cycle them first.
    For session-only volatile Analog FPV without touching /vendor, use
    ../sdr/odji_analog_start.sh.

PREREQUISITES (one-time on PC/Mac):
  - macOS   : brew install android-platform-tools libusb
  - Linux   : sudo apt install android-tools-adb libusb-1.0-0 python3-venv
  - Windows : Python 3 + Android Platform-Tools (adb.exe) + libusb driver
  - toolya  : REQUIRED to set SELinux Permissive (see the SELinux note above).
              Third-party, built separately (grom-labs, https://toolya.dev, AGPL-3.0).
              Put it on PATH or export ODJI_TOOLYA=/path/to/toolya before running.
              (pyusb is auto-bootstrapped by install.sh into a local .venv.)
  (The Python package 'pyusb' is auto-installed into .venv on first run.)

ONE-CLICK INSTALLATION:
  - macOS   : Double-click "Install_Analog_FPV.command"
              (or in Terminal: ./install.sh)
  - Linux   : ./install.sh
  - Windows : Double-click "install.bat"

WHAT HAPPENS AUTOMATICALLY:
  1. Waits for USB-C / OTG connection to DJI Goggles 3.
  2. Reads model & firmware version over DUML and checks compatibility.
  3. Enables session ADB root shell (DUML 0x1b / 07 / 60..6f) and waits
     for USB re-enumeration.
  4. Runs a /vendor write pre-flight check (never leaves /vendor mounted rw).
  5. Creates a verified backup of /vendor/lib64/gps.default.so (locally in
     backups/ and on-device).
  6. Installs the v9.0 stack into /vendor/odji/ (0 /system writes), runs a
     live dlopen() + HMI pre-flight check BEFORE patching gps.default.so,
     verifies all MD5s + SELinux labels, and launches the UI live.

IN-GOGGLES USAGE (no PC required):
  - On power-on, the goggles always boot 100% into stock DJI O4 digital mode
    with AnalG3N QoL mods active (15 s O4 camera-cal auto-hide, audio policy,
    custom wallpapers, optional Night Green tint).
  - Open AnalG3N Menu: Hold 5D Stick UP (~0.6 s) anywhere, or press 5D OK in
                       live Analog view. Pure 4-button DJI Native Cascade:
                       UP/DOWN move, OK toggle/open, BACK step back, LEFT/RIGHT
                       adjust inline sliders (Buzzer Volume) & 11x8 Channel Grid.
    * ANALOG FPV     : Start/Exit Analog, Band, Channel, QUALITY/FAST B/W/RAW,
                       4:3/16:9/ZOOM, Antenna, Gain, Auto Search, Analog DVR
    * AUDIO & BEEPS  : DJI Menu Beeps, DJI Warnings, AnalG3N Beeps, Hardware PWM
                       Volume Slider (0-100%), 6 Sound Packs, Silent Preset
    * DISPLAY & UI   : 7 Themes (incl. Night Green), System-Wide Stock UI Night
                       Tint, Menu Side (Left/Right), 7 Built-In OLED Wallpapers
    * WARNINGS & QOL : O4 Cam Cal Banner (Auto 15s / Always Hide / Stock),
                       Startup Mode
    * SYSTEM & LOGS  : Safe Internal Diagnostic Log Cleaner (SD never touched),
                       Live Telemetry Stats, Diagnostic Capture
  - Switch to Analog : Status -> Switch Aircraft -> "Analog FPV"
  - Return to DJI O4 : Select any DJI aircraft, short-press BACK in live Analog
                       view, or reboot the goggles.

PERFORMANCE (v9.0 Reworked Low-Latency Pipeline on DJI Goggles 3):
  - Rolling Half-Field Beam-Racing TBC (zero-queue 1 MiB USB3 ring, 32x8 KiB
    Sparrow2 M7 TX ring, zero-wait warm DMA header, cross-process futex wakeup,
    3-core AArch64 NEON dirty-band OLED blit — no stale field FIFO queuing!).
  - QUALITY COLOR : 50 FPS PAL / 60 FPS NTSC half-field beam-raced (~25-35 ms
                    target glass-to-glass, 2D PAL comb, NEON 4:3/16:9 band blit)
  - FAST B/W      : 50 FPS PAL / 60 FPS NTSC (4-tap anti-alias, ultra-low load)
  - RAW CLR       : Unfiltered color debug mode
  - 100% RX-only (TXDFE registers hard-blocked in the M7 hook).

MAINTENANCE, REINSTALL & EMERGENCY RECOVERY:
  Run "./uninstall.sh" (or double-click "Uninstall_Analog_FPV.command" /
  "uninstall.bat") to open the interactive 4-option maintenance menu:

    [1] Uninstall (Standard factory-stock removal)
        Removes /vendor/odji and restores stock /vendor/lib64/gps.default.so.
        Automatically falls back to option [3] if uninstall.sh is missing/fails.

    [2] Reinstall / Repair (./install.sh --reinstall)
        Rewrites all v9.0 files, permissions, SELinux labels, and boot hook,
        clears stale crash-guard/DISABLED files, and can repair a damaged
        gps.default.so from stock backup.

    [3] Emergency Backup Restore (./install.sh --restore-backup [PATH])
        Independent of /vendor/odji/uninstall.sh — 4 recovery tiers:
          Tier 1: Local backup under backups/<serial>_<date>/gps.default.so.stock
          Tier 2: On-device backup (/data/local/tmp/odji_backup/gps.default.so.stock)
          Tier 3: On-device /vendor/odji/gps.default.so.stock
          Tier 4: Bit-exact 18-byte inverse reconstruction from live gps.default.so
        Validates every restored ELF live via dlopen() + HMI before writing!

    [4] Status (./install.sh --status)
        Read-only check of firmware, RF state, /vendor mount, and render health.

SAFETY SWITCHES:
  - Instant kill switch (no /vendor write needed):
      adb shell 'touch /data/local/tmp/odji/DISABLED'
  - Self-healing watchdog: if modded dji_glasses ever exits unexpectedly,
    the goggles immediately restart stock DJI UI (zero black-screen risk).
  - Dry-run without touching /vendor:
      ./install.sh --dry-run  |  ./install.sh --reinstall --dry-run
      ./install.sh --restore-backup --dry-run
