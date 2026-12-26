/* FILE: user/user.ld */
/* Minimal static user executable linker script (any architecture) */

ENTRY(_start)

SECTIONS {
    . = 0x10000;

    .text : ALIGN(4096) {
        KEEP(*(.text.start));
        *(.text .text.*);
    }

    .rodata : ALIGN(4096) {
        *(.rodata .rodata.*);
    }

    .data : ALIGN(4096) {
        *(.data .data.*);
        *(.sdata .sdata.*);        /* small data (clang 18 puts small globals here) */
    }

    .bss : ALIGN(4096) {
        *(.bss .bss.* .sbss .sbss.*);
    }
}
