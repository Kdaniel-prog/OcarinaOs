; distribution/installer/start.asm
; ELF entry point of ocarina-install and ocarina-mount: passes argc and argv to program_main, then exits with its status.

bits 64
section .text
global _start
extern program_main

_start:
    xor rbp, rbp          ; ABI: clear frame pointer
    mov rdi, [rsp]        ; argc
    lea rsi, [rsp + 8]    ; argv
    and rsp, -16
    call program_main
    mov edi, eax
    mov eax, 60           ; exit
    syscall
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
