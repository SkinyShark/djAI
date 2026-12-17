ENTRY(rk_cp_idle)
MEMORY {
    ITCM (rx) : ORIGIN = 0x6e500, LENGTH = 0x1b00
    RAM (rw) : ORIGIN = 0x611fe000, LENGTH = 0x1000
}
SECTIONS {
    .text : { KEEP(*(.text.entry)) *(.text .text.*) *(.rodata .rodata.*) . = ALIGN(4); } > ITCM
    .data : { *(.data .data.*) } > ITCM
    .bss (NOLOAD) : {
        __cp_bss_start = .;
        *(.bss .bss.*) *(COMMON)
        __cp_bss_end = .;
    } > RAM
    /* the CP loop's own stack, never the stock idle task's (rk_cp_fusion.c rk_cp_idle) */
    .stack (NOLOAD) : {
        . = ALIGN(8);
        __cp_stack_bottom = .;
        . = ORIGIN(RAM) + LENGTH(RAM);
        __cp_stack_top = .;
    } > RAM
    ASSERT(__cp_stack_top - __cp_stack_bottom >= 0x800, "CP stack below 2 KiB")
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.note*) }
}
