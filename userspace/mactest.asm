; mactest.asm — minimal Mach-O 64-bit executable for OcarinaOs macOS personality
;
; File layout:
;   0x0000 – 0x0FFF : page 0 — Mach-O header + load commands + padding
;   0x1000 – 0x1FFF : page 1 — __TEXT,__text code (entry point)
;
; __TEXT segment covers both pages (vmaddr=0x100000000, vmsize=0x2000).
; Entry = 0x100001000  (VA of page 1).
;
; Syscall ABI (macOS x86_64 BSD class):
;   rax = syscall number, args in rdi rsi rdx r10 r8 r9
;   write = 4,  exit = 1
;
; Build: nasm -f bin mactest.asm -o mactest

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
_start:
    ; write(1, msg, msg_len)  — BSD syscall 4
    mov     rax, 4
    mov     rdi, 1
    lea     rsi, [rel msg]
    mov     rdx, msg_len
    syscall

    ; exit(0)  — BSD syscall 1
    mov     rax, 1
    xor     rdi, rdi
    syscall

msg:    db "Hello from macOS userspace!", 10
msg_len equ $ - msg

; ── Pad to end of page 1 ──────────────────────────────────────────────────────
times (2 * PAGE - ($ - header_start)) db 0
