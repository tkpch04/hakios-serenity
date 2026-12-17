/*
 * Linker script for sprdloader on Redmi A5 (serenity, Unisoc T7250 / UMS9230E).
 * U-Boot loads boot_b kernel Image to 0x80080000 with MMU and caches off.
 */
ENTRY(_start)

SECTIONS
{
    . = 0x80080000;

    .text : {
        *(.text.boot)
        *(.text .text.*)
    }

    .rodata : {
        *(.rodata .rodata.*)
    }

    .data : {
        *(.data .data.*)
    }

    .bss : {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    }

    . = ALIGN(16);
    __loader_end = .;
}
