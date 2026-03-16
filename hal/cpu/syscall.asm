bits 64
section .text

global syscall_entry
global linux_enter_userspace
extern syscall_dispatch

; ── SYSCALL entry point (installed as LSTAR MSR) ──────────────────────────────
;
; CPU state on entry:
;   RAX = syscall number
;   RCX = user RIP  (saved by the SYSCALL instruction)
;   R11 = user RFLAGS (saved by the SYSCALL instruction)
;   RDI/RSI/RDX/R10/R8/R9 = arguments 1-6 (Linux ABI uses R10 for arg4, not RCX)
;   RSP = user RSP  (SYSCALL does NOT change the stack pointer)
;
; GS.base points to per_cpu_t { user_rsp@+0, kernel_rsp@+8 }
; after swapgs swaps in KERNEL_GS_BASE.
;
; Stack layout on kernel stack during dispatch (relative to kernel_rsp):
;   [kernel_rsp -  8]  user RIP  (rcx)
;   [kernel_rsp - 16]  user RFLAGS (r11)
;   [kernel_rsp - 24]  a6 (original r9, passed as 7th C arg on stack)
;   [kernel_rsp - 32]  return address pushed by CALL syscall_dispatch

syscall_entry:
    swapgs                          ; GS.base ← KERNEL_GS_BASE (per_cpu_data)
    mov [gs:0], rsp                 ; per_cpu_data.user_rsp = user RSP
    mov rsp, [gs:8]                 ; RSP = per_cpu_data.kernel_rsp (top of kernel stack)

    ; Preserve registers that o64 sysret needs
    push rcx                        ; user RIP
    push r11                        ; user RFLAGS

    ; Rearrange registers for C calling convention:
    ;   C ABI:    #1=rdi  #2=rsi  #3=rdx  #4=rcx  #5=r8   #6=r9  #7=[rsp+8]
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

    add rsp, 8                      ; remove a6 from stack
    pop r11                         ; restore user RFLAGS for o64 sysret
    pop rcx                         ; restore user RIP  for o64 sysret

    mov rsp, [gs:0]                 ; restore user RSP (before swapgs)
    swapgs                          ; GS.base ← user GS
    o64 sysret

; ── linux_enter_userspace(rip, rsp, rflags) ───────────────────────────────────
;
; Called once from the kernel to enter a Linux process for the first time.
; Uses IRETQ instead of SYSRETQ to avoid non-canonical RIP checks and other
; SYSRETQ restrictions that vary between CPU vendors and emulators.
;
; rdi = user entry RIP
; rsi = user RSP
; rdx = user RFLAGS  (use 0x202: IF=1, reserved bit 1 set)
;
; IRETQ frame layout (pushed onto the current kernel stack, top to bottom):
;   SS     = GDT_USER_SS | RPL=3 = 0x1B
;   RSP    = user stack pointer
;   RFLAGS = user RFLAGS
;   CS     = GDT_USER_CS | RPL=3 = 0x23
;   RIP    = user entry point
linux_enter_userspace:
    push qword 0x1B                 ; SS  = user SS  (0x18 | RPL=3)
    push rsi                        ; RSP = user RSP
    push rdx                        ; RFLAGS
    push qword 0x23                 ; CS  = user CS  (0x20 | RPL=3)
    push rdi                        ; RIP = user entry point
    swapgs                          ; switch to user GS (KERNEL_GS_BASE → per_cpu_data)
    iretq                           ; enter ring 3
