/* FILE: user/user.ld */
/* Minimal RV64 static user executable linker script */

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
    }

    .bss : ALIGN(4096) {
        *(.bss .bss.* .sbss .sbss.*);
    }
}
