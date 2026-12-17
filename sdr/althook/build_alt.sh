#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Builds the alternative hook (s2_ap_hook_alt.bin, ITCM 0x51000) and its second-core image (s2_cp_alt.bin, 0x6e500).
set -e
cd "$(dirname "$0")"
CC=arm-none-eabi-gcc
CF="-mcpu=cortex-m7 -mthumb -Os -ffreestanding -fno-builtin -nostdlib -fno-tree-loop-distribute-patterns -Wa,--noexecstack -Wno-attributes -I."
python3 -I gen_angle.py > quad_angle.c
$CC $CF -ffunction-sections -fdata-sections -Wl,--gc-sections -Wno-incompatible-pointer-types \
    -DRK_QUAD_IQ8X4 -DRK_G3_SHARED_SCRATCH -DRK_USB_TX_POOL -DRK_NO_LEGACY_STREAMS -DRK_FAST_GAIN -DRK_CP_FUSION \
    -T rk_s2_hook.ld -Wl,-e,rk_omc_hook -o hook.elf rk_s2_hook.c quad.c quad_angle.c quad_phase.S
arm-none-eabi-objcopy -O binary -j .text -j .data hook.elf s2_ap_hook_alt.bin
[ "$(arm-none-eabi-nm hook.elf | awk '/ rk_omc_hook$/{print $1}')" = 00051000 ] || { echo "entry not at 0x51000"; exit 1; }
[ "$(wc -c < s2_ap_hook_alt.bin)" -le 24576 ] || { echo "hook does not fit 24 KiB ITCM"; exit 1; }
$CC $CF -DRK_QUAD_FUSION_ONLY -T rk_cp_fusion.ld -Wl,-e,rk_cp_idle -o cp.elf rk_cp_fusion.c quad.c quad_fm.S cp_memset.c
arm-none-eabi-objcopy -O binary cp.elf s2_cp_alt.bin
[ "$(wc -c < s2_cp_alt.bin)" -le 6912 ] || { echo "second-core image does not fit 0x1b00"; exit 1; }
rm -f hook.elf cp.elf quad_angle.c
echo "Built s2_ap_hook_alt.bin ($(wc -c < s2_ap_hook_alt.bin) bytes), s2_cp_alt.bin ($(wc -c < s2_cp_alt.bin) bytes)"
