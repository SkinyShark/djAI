#!/usr/bin/env bash
# Reproducibly rebuilds all open-source binaries in installer/payload/ from sdr/ and mods/
# and optionally packages a standalone release ZIP (zero proprietary DJI files).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PAY="$ROOT/installer/payload"

echo "[1/3] Building sdr/ Cortex-M7 hooks, ARM64 daemon, usb3 ctl, die_probe, and libodji_boot.so..."
(cd "$ROOT/sdr" && ./build.sh)

echo "[2/3] Building mods/ via Android NDK (or Docker)..."
if ! command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    NDK_BIN="$(ls -d "$HOME"/Library/Android/sdk/ndk/*/toolchains/llvm/prebuilt/*/bin 2>/dev/null | tail -n 1 || true)"
    [ -n "$NDK_BIN" ] && export PATH="$NDK_BIN:$PATH"
fi
if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    make -C "$ROOT/mods" CC=aarch64-linux-android28-clang all
else
    make -C "$ROOT/mods" docker
fi

echo "[3/3] Staging fresh open-source binaries into installer/payload/..."
mkdir -p "$PAY/mods" "$PAY/bg"
cp "$ROOT/sdr/s2_ap_hook_g3.bin" "$PAY/"
cp "$ROOT/sdr/s2_ap_hook.bin" "$PAY/"
cp "$ROOT/sdr/s2_ap_hook_tg.bin" "$PAY/"
cp "$ROOT/sdr/s2_sdr_daemon" "$PAY/"
cp "$ROOT/sdr/s2_usb3_ctl" "$PAY/"
cp "$ROOT/sdr/die-usb/die_probe" "$PAY/"
cp "$ROOT/sdr/libodji_boot.so" "$PAY/b.so"
cp "$ROOT/sdr/s2_rf_switch.sh" "$PAY/"
cp "$ROOT/sdr/odji_ensure_live.sh" "$PAY/"
cp "$ROOT/mods/build/djai_cast" "$PAY/" 2>/dev/null || echo "  note: djai_cast not built (picture sharing left out)"
cp "$ROOT/tools/cast/djai_share.sh" "$PAY/"
cp "$ROOT/sdr/odji_boot.sh" "$PAY/"
cp "$ROOT/sdr/odji_uninstall.sh" "$PAY/uninstall.sh"
cp "$ROOT/mods/build/libodji_loader.so" "$PAY/"
for m in mod_display_hook.so mod_input_guard.so mod_sdr_view.so mod_analog_menu.so mod_switch_aircraft.so mod_sounds.so mod_background.so mod_cal_hide.so; do
    cp "$ROOT/mods/build/$m" "$PAY/mods/$m"
done
rm -f "$PAY/bg/"*.jpg "$PAY/bg/"*.rgb
cp "$ROOT/mods/mods/analog-menu/wallpapers/"*.jpg "$PAY/bg/" 2>/dev/null || true
for j in "$PAY/bg/"*.jpg; do    # the menu lays these raw pictures over the whole screen
    python3 "$ROOT/mods/mods/analog-menu/wall_raw.py" "$j" >/dev/null
done
python3 "$ROOT/installer/installer.py" --selftest
echo "OK: installer/payload/ refreshed and verified!"
