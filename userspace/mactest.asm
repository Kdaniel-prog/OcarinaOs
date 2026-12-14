; mactest.asm — Mach-O 64-bit boot test of the macOS personality (nasm -f bin); checks listed in docs/security.md.

BITS 64
ORG 0x100000000

MH_MAGIC_64     equ 0xFEEDFACF
CPU_TYPE_X86_64 equ 0x01000007
CPU_SUBTYPE_ALL equ 0x00000003
MH_EXECUTE      equ 0x00000002
MH_FLAG_PIE     equ 0x00200000

LC_SEGMENT_64   equ 0x00000019
LC_UNIXTHREAD   equ 0x00000005

VM_PROT_RX      equ 5   ; READ | EXECUTE

PAGE            equ 0x1000

; ── mach_header_64 (32 bytes) ─────────────────────────────────────────────────
header_start:
dd MH_MAGIC_64
dd CPU_TYPE_X86_64
dd CPU_SUBTYPE_ALL
dd MH_EXECUTE
dd 2                            ; ncmds: LC_SEGMENT_64 + LC_UNIXTHREAD
dd (lc_end - lc_start)         ; sizeofcmds
dd MH_FLAG_PIE
dd 0

lc_start:

; ── LC_SEGMENT_64 __TEXT — covers pages 0 and 1 ───────────────────────────────
; Page 0 (file 0x0000): header + load commands + padding
; Page 1 (file 0x1000): code  →  VA 0x100001000 = entry point
dd LC_SEGMENT_64
dd 72                           ; cmdsize (no sections)
db "__TEXT",0,0,0,0,0,0,0,0,0,0 ; segname[16]
dq 0x100000000                  ; vmaddr
dq 2 * PAGE                     ; vmsize  = 0x2000 (2 pages)
dq 0                            ; fileoff = 0
dq 2 * PAGE                     ; filesize = 0x2000
dd VM_PROT_RX                   ; maxprot
dd VM_PROT_RX                   ; initprot
dd 0                            ; nsects
dd 0                            ; flags

; ── LC_UNIXTHREAD (x86_THREAD_STATE64, flavor=4) ──────────────────────────────
; cmdsize = 8 (cmd+size) + 8 (flavor+count) + 21*8 (state) = 184 bytes
dd LC_UNIXTHREAD
dd 184
dd 4                            ; flavor = x86_THREAD_STATE64
dd 42                           ; count  = 42 dwords
; registers: rax rbx rcx rdx rdi rsi rbp rsp r8-r15 rip rflags cs fs gs
dq 0,0,0,0,0,0,0,0             ; rax–rsp
dq 0,0,0,0,0,0,0,0             ; r8–r15
dq 0x100001000                  ; rip = start of page 1
dq 0x202                        ; rflags (IF=1, reserved=1)
dq 0,0,0                        ; cs fs gs

lc_end:

; ── Pad page 0 to 0x1000 bytes ────────────────────────────────────────────────
times (PAGE - ($ - header_start)) db 0

; ── Page 1: code (entry at VA 0x100001000 = file offset 0x1000) ───────────────
BSD_EXIT               equ 1
BSD_WRITE              equ 4
BSD_UNKNOWN_CALL       equ 500
MACH_UNKNOWN_TRAP      equ -100        ; Mach traps are negative in RAX
BSD_EFAULT             equ 14
BSD_ENOSYS             equ 78
KERN_INVALID_ARGUMENT  equ 4
KERNEL_POINTER         equ -0x80000000 ; 0xFFFFFFFF80000000, the kernel image

_start:
    mov     rax, BSD_WRITE
    mov     rdi, 1
    lea     rsi, [rel hello]
    mov     rdx, hello_length
    syscall

    ; kernel memory never reaches the console: carry flag set, RAX = EFAULT
    mov     r12d, 1
    mov     rax, BSD_WRITE
    mov     rdi, 1
    mov     rsi, KERNEL_POINTER
    mov     rdx, 16
    syscall
    jnc     failed
    cmp     rax, BSD_EFAULT
    jne     failed

    mov     r12d, 2
    mov     rax, BSD_UNKNOWN_CALL
    syscall
    jnc     failed
    cmp     rax, BSD_ENOSYS
    jne     failed

    mov     r12d, 3
    mov     rax, MACH_UNKNOWN_TRAP
    syscall
    cmp     rax, KERN_INVALID_ARGUMENT
    jne     failed

    mov     rax, BSD_WRITE
    mov     rdi, 1
    lea     rsi, [rel passed]
    mov     rdx, passed_length
    syscall
    xor     r12d, r12d
failed:
    mov     rax, BSD_EXIT
    mov     edi, r12d
    syscall
    ud2

hello:  db "Hello from macOS userspace!", 10
hello_length equ $ - hello
passed: db "OCARINA-MACH-SECURITY-OK", 10
passed_length equ $ - passed

; ── Pad to end of page 1 ──────────────────────────────────────────────────────
times (2 * PAGE - ($ - header_start)) db 0
