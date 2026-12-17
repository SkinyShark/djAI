#!/bin/sh
# The second-core image: cp_fuse.bin, loaded by s2_rf_switch.sh into CP ITCM at 0x7006e500
set -e
cd "$(dirname "$0")"
arm-none-eabi-gcc -mcpu=cortex-m7 -mthumb -Os -ffreestanding -fno-builtin -nostdlib -fno-tree-loop-distribute-patterns \
    -ffunction-sections -Wall -Wextra -Wa,--noexecstack -T cp_fuse.ld -Wl,-e,cpf_idle -Wl,--gc-sections \
    -o cp_fuse.elf cp_fuse.c fuse.c fuse_mac.S
arm-none-eabi-objcopy -O binary cp_fuse.elf cp_fuse.bin
echo "Built cp_fuse.bin ($(wc -c < cp_fuse.bin | tr -d ' ') bytes)"
