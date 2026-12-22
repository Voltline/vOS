/* FILE: kernel/kernel.ld */
/* vOS RV64 linker script */

ENTRY(boot)

SECTIONS {
    . = 0x80200000; /* OpenSBI default payload load address on QEMU virt */

    .text : {
        KEEP(*(.text.boot));
        *(.text .text.*);
    }

    .rodata : ALIGN(8) {
        *(.rodata .rodata.*);
    }

    .data : ALIGN(8) {
        *(.data .data.*);
    }

    .bss : ALIGN(8) {
        __bss = .;
        *(.bss .bss.* .sbss .sbss.*);
        __bss_end = .;
    }

    . = ALIGN(16);
    . += 128 * 1024; /* 128 KiB kernel boot stack */
    __stack_top = .;
}
