; distribution/userspace/install_test/start.asm
; ELF entry point: calls install_test_main() then sys_exit(0).

bits 64
section .text
global _start
extern install_test_main

_start:
    xor rbp, rbp          ; ABI: clear frame pointer
    call install_test_main
    xor rdi, rdi
    mov rax, 60
    syscall
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
