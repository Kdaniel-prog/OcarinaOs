; distribution/desktop/splash/start.asm
; ELF entry point of the boot splash: splash_main never returns.

bits 64
section .text
global _start
extern splash_main

_start:
    xor rbp, rbp          ; ABI: clear frame pointer
    call splash_main
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
