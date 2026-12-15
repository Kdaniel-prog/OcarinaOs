; distribution/userspace/uevent_test/start.asm
; ELF entry point: calls uevent_test_main() then sys_exit(0).

bits 64
section .text
global _start
extern uevent_test_main

_start:
    xor rbp, rbp          ; ABI: clear frame pointer
    call uevent_test_main
    ; sys_exit(0)
    xor rdi, rdi
    mov rax, 60
    syscall
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
