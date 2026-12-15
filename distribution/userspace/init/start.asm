; distribution/userspace/init/start.asm
; ELF entry point of init: init_main never returns.

bits 64
section .text
global _start
extern init_main

_start:
    xor rbp, rbp          ; ABI: clear frame pointer
    call init_main
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
