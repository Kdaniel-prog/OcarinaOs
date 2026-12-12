bits 64
section .text

global syscall_entry
global linux_enter_userspace
global linux_fork_enter_userspace
extern syscall_dispatch

; ── SYSCALL entry point (installed as LSTAR MSR) ──────────────────────────────
;
; CPU state on entry:
;   RAX = syscall number
;   RCX = user RIP  (saved by the SYSCALL instruction)
;   R11 = user RFLAGS (saved by the SYSCALL instruction)
;   RDI/RSI/RDX/R10/R8/R9 = arguments 1-6 (Linux ABI: R10=arg4, not RCX)
;   RSP = user RSP  (SYSCALL does NOT change the stack pointer)
;
; Linux ABI contract: after SYSRET, all registers except RAX, RCX, R11 must
; be identical to their values on SYSCALL entry. We achieve this by saving the
; six syscall-argument registers on the kernel stack and restoring them before
; SYSRET.  RCX and R11 are destroyed by the SYSCALL/SYSRET pair itself (the
; CPU uses them to save/restore RIP and RFLAGS), which is the documented ABI.
;
; Kernel stack frame layout (top = low address = current RSP after push):
;   [RSP+ 0]  user RCX  (user RIP for sysret)
;   [RSP+ 8]  user R11  (user RFLAGS for sysret)
;   [RSP+16]  user RDI  (a1, saved so we can restore before sysret)
;   [RSP+24]  user RSI  (a2)
;   [RSP+32]  user RDX  (a3)
;   [RSP+40]  user R10  (a4)
;   [RSP+48]  user R8   (a5)
;   [RSP+56]  user R9   (a6, also passed on stack as 7th C arg)
;   [RSP+64]  ← sub rsp,8 slot for 7th C arg (r9 copy for C ABI)
;   [RSP+72]  return address pushed by CALL syscall_dispatch

syscall_entry:
    swapgs                          ; GS.base ← KERNEL_GS_BASE (per_cpu_data)
    mov [gs:0],  rsp                ; per_cpu_data.user_rsp    = user RSP
    mov [gs:16], rcx                ; per_cpu_data.user_rip    = user RIP  (for fork)
    mov [gs:24], r11                ; per_cpu_data.user_rflags = user RFLAGS (for fork)
    mov rsp, [gs:8]                 ; RSP = per_cpu_data.kernel_rsp

    ; Save everything userspace expects to find unchanged after the syscall.
    ; RCX and R11 are clobbered by SYSCALL/SYSRET (documented in Linux ABI).
    push rcx                        ; [RSP+ 0]  user RIP
    push r11                        ; [RSP+ 8]  user RFLAGS
    push rdi                        ; [RSP+16]  a1
    push rsi                        ; [RSP+24]  a2
    push rdx                        ; [RSP+32]  a3
    push r10                        ; [RSP+40]  a4
    push r8                         ; [RSP+48]  a5
    push r9                         ; [RSP+56]  a6

    ; Rearrange registers for C calling convention:
    ;   C ABI:   #1=rdi  #2=rsi  #3=rdx  #4=rcx  #5=r8   #6=r9  #7=[rsp+8]
    ;   Linux:  nr=rax  a1=rdi  a2=rsi  a3=rdx  a4=r10  a5=r8  a6=r9
    sub rsp, 8
    mov [rsp], r9                   ; a6 → 7th C arg on stack
    mov r9,  r8                     ; a5 → r9
    mov r8,  r10                    ; a4 → r8
    mov rcx, rdx                    ; a3 → rcx
    mov rdx, rsi                    ; a2 → rdx
    mov rsi, rdi                    ; a1 → rsi
    mov rdi, rax                    ; nr → rdi

    call syscall_dispatch            ; int64_t syscall_dispatch(nr, a1..a6)
                                     ; return value in rax

    add rsp, 8                      ; remove 7th-arg slot

    ; Restore user registers (Linux ABI: all regs except rax/rcx/r11 preserved)
    pop r9                          ; [RSP+56]  restore a6 / user R9
    pop r8                          ; [RSP+48]  restore a5 / user R8
    pop r10                         ; [RSP+40]  restore a4 / user R10
    pop rdx                         ; [RSP+32]  restore a3 / user RDX
    pop rsi                         ; [RSP+24]  restore a2 / user RSI
    pop rdi                         ; [RSP+16]  restore a1 / user RDI
    pop r11                         ; [RSP+ 8]  user RFLAGS for sysret
    pop rcx                         ; [RSP+ 0]  user RIP   for sysret

    cli                             ; no interrupt may run on the user stack or GS
    mov rsp, [gs:0]                 ; restore user RSP (before swapgs)
    swapgs                          ; GS.base ← user GS
    o64 sysret

; ── linux_enter_userspace(rip, rsp, rflags) ───────────────────────────────────
;
; Called once from the kernel to enter a Linux process for the first time.
; Uses IRETQ instead of SYSRETQ to avoid non-canonical RIP checks.
;
; rdi = user entry RIP
; rsi = user RSP
; rdx = user RFLAGS  (use 0x202: IF=1, reserved bit 1 set)
linux_enter_userspace:
    push qword 0x1B                 ; SS  = user SS  (0x18 | RPL=3)
    push rsi                        ; RSP = user RSP
    push rdx                        ; RFLAGS
    push qword 0x23                 ; CS  = user CS  (0x20 | RPL=3)
    push rdi                        ; RIP = user entry point
    cli                             ; no interrupt between swapgs and iretq
    swapgs                          ; switch to user GS
    iretq                           ; enter ring 3

; ── linux_fork_enter_userspace(rip, rsp, rflags) ──────────────────────────────
; Identical to linux_enter_userspace except rax=0 so fork() returns 0 in child.
linux_fork_enter_userspace:
    push qword 0x1B
    push rsi
    push rdx
    push qword 0x23
    push rdi
    cli
    swapgs
    xor eax, eax                    ; child fork() return value = 0
    iretq
