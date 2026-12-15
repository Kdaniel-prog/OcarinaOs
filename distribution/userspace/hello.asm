; distribution/userspace/hello.asm
; Minimal Linux x86-64 user-space test program.
; Compiled as a static, position-independent ELF64 executable.
; Does NOT use libc – only raw Linux syscalls.
;
; Build (in WSL2):
;   nasm -f elf64 distribution/userspace/hello.asm -o distribution/userspace/hello.o
;   x86_64-linux-gnu-ld -static -nostdlib -e _start \
;       distribution/userspace/hello.o -o distribution/userspace/hello

bits 64

section .rodata
msg     db "Hello from Linux userspace!", 10
msglen  equ $ - msg

section .text
global _start

_start:
    ; write(1, msg, msglen)
    mov rax, 1          ; sys_write
    mov rdi, 1          ; fd = stdout
    lea rsi, [rel msg]  ; buf
    mov rdx, msglen     ; count
    syscall

    ; exit(0)
    mov rax, 60         ; sys_exit
    xor rdi, rdi        ; exit code 0
    syscall
