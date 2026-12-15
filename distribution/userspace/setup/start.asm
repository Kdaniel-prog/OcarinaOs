bits 64
section .text
global _start
extern setup_main

_start:
    xor rbp, rbp
    call setup_main
    xor rdi, rdi
    mov rax, 60
    syscall
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
