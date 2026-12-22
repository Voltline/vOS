/* FILE: kernel/kernel.ld */
/* vOS RV64 linker script with page-aligned section boundaries for Sv39 */

ENTRY(boot)

SECTIONS {
    . = 0x80200000; /* OpenSBI default payload load address on QEMU virt */
    __kernel_base = .;

    .text : ALIGN(4096) {
        __text_start = .;
        KEEP(*(.text.boot));
        *(.text .text.*);
        . = ALIGN(4096);
        __text_end = .;
    }

    .rodata : ALIGN(4096) {
        __rodata_start = .;
        *(.rodata .rodata.*);
        . = ALIGN(4096);
        __rodata_end = .;
    }

    .data : ALIGN(4096) {
        __data_start = .;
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

    . = ALIGN(4096);
    __data_end = .;

    __free_ram = .;
    /* Reserve 64 MiB of contiguous physical RAM for the page frame allocator.
     * On QEMU virt (default 128 MiB at 0x80000000..0x88000000), this stays
     * well below the OpenSBI-placed FDT/DTB region near 0x87e00000. */
    . += 64 * 1024 * 1024;
    __free_ram_end = .;
}
