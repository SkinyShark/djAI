#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

fsize() { wc -c < "$1" | tr -d ' '; }

AARCH64_CC="${AARCH64_CC:-}"
if [ -z "$AARCH64_CC" ]; then
    if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
        AARCH64_CC="aarch64-linux-android28-clang"
    elif [ "$(uname -s)" = "Darwin" ] && ls "$HOME"/Library/Android/sdk/ndk/*/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android28-clang >/dev/null 2>&1; then
        AARCH64_CC="$(ls -d "$HOME"/Library/Android/sdk/ndk/*/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android28-clang | tail -n 1)"
    elif command -v clang >/dev/null 2>&1; then
        AARCH64_CC="clang --target=aarch64-linux-gnu"
    fi
fi

CFLAGS="-mcpu=cortex-m7 -mthumb -Os -ffreestanding -fno-builtin -nostdlib -Wall -Wextra"

arm-none-eabi-gcc $CFLAGS -T s2_sdr.ld s2_sdr_agent.c -o s2_sdr_agent.elf
arm-none-eabi-objcopy -O binary s2_sdr_agent.elf s2_sdr_agent.bin
echo "Built s2_sdr_agent.bin ($(fsize s2_sdr_agent.bin) bytes)"

arm-none-eabi-gcc $CFLAGS -T s2_ap_hook.ld s2_ap_hook.c -o s2_ap_hook.elf
arm-none-eabi-objcopy -O binary s2_ap_hook.elf s2_ap_hook.bin
echo "Built s2_ap_hook.bin ($(fsize s2_ap_hook.bin) bytes)"

# Check entry symbol is exact 0x00051000
arm-none-eabi-nm s2_ap_hook.elf | grep -E "odji_omc_hook|odji_sdr_task|__bss"

arm-none-eabi-gcc $CFLAGS -DTARGET_G3_1400 -T s2_ap_hook.ld s2_ap_hook.c -o s2_ap_hook_g3.elf
arm-none-eabi-objcopy -O binary s2_ap_hook_g3.elf s2_ap_hook_g3.bin
echo "Built s2_ap_hook_g3.bin ($(fsize s2_ap_hook_g3.bin) bytes)"
sh cpfuse/build_cp.sh
cp cpfuse/cp_fuse.bin s2_cp_fuse.bin
sh althook/build_alt.sh
cp althook/s2_ap_hook_alt.bin althook/s2_cp_alt.bin .
sh tghook/build_tg.sh
cp tghook/s2_ap_hook_tg.bin .

arm-none-eabi-nm s2_ap_hook_g3.elf | grep -E "odji_omc_hook|odji_sdr_task|__bss"

# Cross-compile freestanding static aarch64 USB 3.0 client & SDR daemon for N3/G3 E3T Linux
if [ -n "$AARCH64_CC" ]; then
    AARCH64_FLAGS="-mcpu=cortex-a53 -O2 -Wall -Wextra -fno-stack-protector -nostdlib -nostdinc -fno-builtin -static -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096"
    if [ -f s2_usb3_ctl.c ]; then
        $AARCH64_CC $AARCH64_FLAGS -o s2_usb3_ctl s2_usb3_ctl.c
        echo "Built s2_usb3_ctl ($(fsize s2_usb3_ctl) bytes)"
    fi
    if [ -f s2_sdr_daemon.c ]; then
        $AARCH64_CC -mcpu=cortex-a53 -O3 -Wall -Wextra -fno-stack-protector -ffreestanding -fno-builtin -nostdlib -static -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096 -DFMCVBS_PROF -o s2_sdr_daemon s2_sdr_daemon.c fm_cvbs_demod.c analog_routes.c x4comb.c tghook/mrc4.c tghook/iqlp.c tghook/libc_min.c tghook/tg_cvbs.c tghook/offset.c tghook/tg_view.c tghook/tg_pic.c
        echo "Built s2_sdr_daemon ($(fsize s2_sdr_daemon) bytes)"
    fi
    if [ -f fm_cvbs_demod.c ]; then
        $AARCH64_CC -mcpu=cortex-a53 -O3 -Wall -Wextra -ffreestanding -fno-builtin -c fm_cvbs_demod.c -o /tmp/fm_cvbs_demod_aarch64.o
        echo "Verified aarch64 cross-compile of fm_cvbs_demod.c ($(fsize /tmp/fm_cvbs_demod_aarch64.o) bytes)"
        rm -f /tmp/fm_cvbs_demod_aarch64.o
    fi
fi

if [ -f dvr_mjpeg.h ] && [ -f test_dvr_mjpeg.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_dvr_mjpeg.c -o /tmp/test_dvr_mjpeg_build
    /tmp/test_dvr_mjpeg_build
    rm -f /tmp/test_dvr_mjpeg_build
fi

if [ -f fm_cvbs_demod.c ] && [ -f test_fm_cvbs.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O3 -Wall -Wextra fm_cvbs_demod.c test_fm_cvbs.c -lm -o /tmp/test_fm_cvbs_build
    /tmp/test_fm_cvbs_build
    rm -f /tmp/test_fm_cvbs_build
fi

if [ -f analog_routes.c ] && [ -f test_analog_routes.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra analog_routes.c test_analog_routes.c -o /tmp/test_analog_routes_build
    /tmp/test_analog_routes_build
    rm -f /tmp/test_analog_routes_build
fi

if [ -f fm_s8_ap.h ] && [ -f test_fm_s8_ap.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_fm_s8_ap.c -lm -o /tmp/test_fm_s8_ap_build
    /tmp/test_fm_s8_ap_build
    rm -f /tmp/test_fm_s8_ap_build
fi

if [ -f analog_offline.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra analog_offline.c fm_cvbs_demod.c analog_routes.c -lm -o /tmp/analog_offline_build
    gcc -O3 -Wall -Wextra fm_cvbs_demod.c test_fm_cvbs.c -lm -o /tmp/test_fm_cvbs_dump
    ODJI_DUMP_PHASE=/tmp/odji_phase.bin /tmp/test_fm_cvbs_dump >/dev/null
    /tmp/analog_offline_build ap8 /tmp/odji_phase.bin /tmp/odji_phase.ppm >/dev/null
    ODJI_DUMP_IQ16=/tmp/odji_iq16.bin /tmp/test_fm_cvbs_dump >/dev/null
    /tmp/analog_offline_build host16 /tmp/odji_iq16.bin /tmp/odji_iq16.ppm 15360000 0 >/dev/null
    if [ -s /tmp/odji_phase.ppm ] && [ -s /tmp/odji_iq16.ppm ]; then
        echo "analog_offline ap8/host16 smoke: OK ($(fsize /tmp/odji_phase.ppm) / $(fsize /tmp/odji_iq16.ppm) B PPM)"
    else
        echo "analog_offline smoke: FAIL" >&2
        exit 1
    fi
    rm -f /tmp/test_fm_cvbs_dump /tmp/odji_phase.bin /tmp/odji_phase.ppm /tmp/odji_iq16.bin /tmp/odji_iq16.ppm
fi

if [ -f die-usb/build.sh ] && [ -n "$AARCH64_CC" ]; then
    AARCH64_CC="$AARCH64_CC" sh die-usb/build.sh
fi

if [ -f odji_boot.c ] && [ -n "$AARCH64_CC" ]; then
    $AARCH64_CC -mcpu=cortex-a53 -Os -Wall -Wextra -fPIC -ffreestanding -nostdlib -fno-builtin -fno-stack-protector -shared -Wl,-soname,libodji_boot.so -Wl,--build-id=none -Wl,-z,max-page-size=4096 -o libodji_boot.so odji_boot.c
    echo "Built libodji_boot.so ($(fsize libodji_boot.so) bytes)"
fi
