/*
 * Sparrow2 AP hook linker script (from OpenDJI sdr/s2_ap_hook.ld, MIT).
 * Code + rodata: unused AP ITCM 0x00051000.. (RX via stock MPU R0).
 * .bss: former LK SRAM 0x61180000.. (RW via stock MPU R4).
 * .usbpool: the last 160 KiB of that window, fixed, for the optional larger usb0bulk10
 * TX buffers (rk_usb_pool.h). Kept apart from .bss so a rebuilt hook never puts its
 * globals where a running driver may still copy. No firmware image we have references
 * 0x61180000..0x611bffff (docs/USB-TX-POOL.md).
 */
ENTRY(rk_omc_hook)

MEMORY
{
    HOOK_ITCM (rx) : ORIGIN = 0x00051000, LENGTH = 24K
    HOOK_RAM  (rw) : ORIGIN = 0x61180000, LENGTH = 96K
    HOOK_POOL (rw) : ORIGIN = 0x61198000, LENGTH = 160K
}

SECTIONS
{
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
    } > HOOK_ITCM

    .data : { *(.data .data.*) } > HOOK_ITCM

    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    } > HOOK_RAM

    .usbpool (NOLOAD) : { *(.usbpool) } > HOOK_POOL

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment)
        *(.note*)
    }
}
