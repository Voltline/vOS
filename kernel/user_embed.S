/* FILE: kernel/user_embed.S */
/* Embed compiled RV64 user ELF64 test binary into kernel .rodata */

.section .rodata
.balign 8
.global _binary_user_hello_elf_start
.global _binary_user_hello_elf_end

_binary_user_hello_elf_start:
    .incbin "build/user_hello.elf"
_binary_user_hello_elf_end:
