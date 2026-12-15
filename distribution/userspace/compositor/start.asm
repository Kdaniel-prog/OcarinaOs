; distribution/userspace/compositor/start.asm — ELF entry point for the compositor
; Calls compositor_main() then exits via syscall 60.

bits 64
global _start
extern compositor_main

section .text
_start:
    xor rbp, rbp          ; clear frame pointer (ABI)
    and rsp, -16          ; 16-byte stack alignment before call
    call compositor_main
    ; compositor_main should not return; belt-and-suspenders exit
    mov rax, 60           ; sys_exit
    xor rdi, rdi
    syscall
    hlt

section .note.GNU-stack noalloc noexec nowrite progbits
