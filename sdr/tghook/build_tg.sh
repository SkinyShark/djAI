#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Builds the second alternative hook (s2_ap_hook_tg.bin, ITCM 0x51000).
set -e
cd "$(dirname "$0")"
CC=arm-none-eabi-gcc
$CC -mcpu=cortex-m7 -mthumb -mfloat-abi=soft -O2 -ffreestanding -fno-builtin -nostdlib -std=gnu11 -Wall -Wextra -Wno-attributes \
    -fno-tree-loop-distribute-patterns -Wa,--noexecstack -I. -T hook.ld -o hook.elf hook.c -lgcc
arm-none-eabi-objcopy -O binary hook.elf s2_ap_hook_tg.bin
[ "$(arm-none-eabi-nm hook.elf | awk '/ odji_omc_hook$/{print $1}')" = 00051000 ] || { echo "entry not at 0x51000"; exit 1; }
[ "$(wc -c < s2_ap_hook_tg.bin)" -le 24576 ] || { echo "hook does not fit 24 KiB ITCM"; exit 1; }
rm -f hook.elf
echo "Built s2_ap_hook_tg.bin ($(wc -c < s2_ap_hook_tg.bin) bytes)"
