/* FILE: kernel/arch/aarch64/kernel.ld */
/* vOS AArch64 linker script: a Linux arm64 Image that QEMU loads 2 MiB into RAM */

ENTRY(_head)

SECTIONS {
    . = 0x40200000; /* RAM base + the Image header's text_offset */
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

    .bss : ALIGN(16) {
        __bss = .;
        *(.bss .bss.* COMMON);
        __bss_end = .;
    }

    . = ALIGN(16);
    . += 128 * 1024; /* 128 KiB kernel boot stack */
    __stack_top = .;

    . = ALIGN(4096);
    __data_end = .;
    __image_size = __data_end - __kernel_base;

    /* Free RAM runs from here to the end of RAM that the device tree reports. */
    __free_ram = .;

    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
