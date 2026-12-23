/* FILE: kernel/arch/riscv/user_embed.S */
/* Embed compiled RV64 user ELF64 images into kernel .rodata */

.section .rodata
.balign 8
.global _binary_user_init_elf_start
.global _binary_user_init_elf_end
.global _binary_user_hello_elf_start
.global _binary_user_hello_elf_end
.global _binary_user_musl_test_elf_start
.global _binary_user_musl_test_elf_end
.global _binary_user_l25_hello_elf_start
.global _binary_user_l25_hello_elf_end
.global _binary_user_sh_elf_start
.global _binary_user_sh_elf_end

_binary_user_init_elf_start:
    .incbin "build/user_init.elf"
_binary_user_init_elf_end:

.balign 8
_binary_user_hello_elf_start:
    .incbin "build/user_hello.elf"
_binary_user_hello_elf_end:

.balign 8
_binary_user_musl_test_elf_start:
    .incbin "build/user_musl_test.elf"
_binary_user_musl_test_elf_end:

.balign 8
_binary_user_l25_hello_elf_start:
    .incbin "build/user_l25_hello.elf"
_binary_user_l25_hello_elf_end:

.balign 8
_binary_user_sh_elf_start:
    .incbin "build/user_sh.elf"
_binary_user_sh_elf_end:
