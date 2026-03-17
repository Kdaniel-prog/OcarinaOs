; userspace/democlient/start.asm — ELF entry for the demo client
bits 64
global _start
extern client_main

section .text
_start:
    xor rbp, rbp
    and rsp, -16
    call client_main
    mov rax, 60
    xor rdi, rdi
    syscall
    hlt
