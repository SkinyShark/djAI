#!/bin/sh
# Build the freestanding static aarch64 usbfs probe for the Sparrow2 die.
# Host needs: clang (any recent) + aarch64-linux-gnu binutils (as/ld).
# Smoke-test locally with: qemu-aarch64 ./die_probe
set -e
cd "$(dirname "$0")"

AARCH64_CC="${AARCH64_CC:-clang --target=aarch64-linux-gnu}"
$AARCH64_CC -mcpu=cortex-a53 -O2 -Wall \
    -fno-stack-protector -nostdlib -nostdinc -fno-builtin \
    -static -Wl,--build-id=none \
    -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096 \
    -o die_probe die_probe.c
# NB: max-page-size=4096 is REQUIRED on the goggles (E3T zv300) — their
# kernel's ELF loader SIGSEGVs on bss-only PT_LOADs aligned to the default
# 64 KiB (verified 2026-11-30: t_bss segfaulted at align 0x10000, ran at 0x1000).

file die_probe
