; distribution/userspace/installer/start.asm
; ELF entry point: passes argc and argv to installer_main, then exits with its status.

bits 64
section .text
global _start
extern installer_main

_start:
    xor rbp, rbp          ; ABI: clear frame pointer
    mov rdi, [rsp]        ; argc
    lea rsi, [rsp + 8]    ; argv
    and rsp, -16
    call installer_main
    mov edi, eax
    mov eax, 60           ; exit
    syscall
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
