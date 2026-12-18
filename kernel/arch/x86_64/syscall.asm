bits 64
section .text

global syscall_entry
global trap_return
global linux_enter_userspace
extern syscall_handle
extern kernel_lock_acquire
extern kernel_lock_release_all
extern scheduler_return_to_user

TRAP_FRAME_CS_OFFSET equ 144        ; 15 registers, vector, error_code, RIP, then CS

; SYSCALL entry (LSTAR). Builds a trap_frame_t (kernel/hal/cpu/trap_frame.h) on the kernel stack,
; so signal delivery, fork and execve can read and rewrite every user register.
; RCX = user RIP, R11 = user RFLAGS, RAX = syscall number, RSP = user RSP.
syscall_entry:
    swapgs                          ; GS.base = this CPU's per_cpu_t
    mov [gs:0], rsp                 ; per_cpu_t.user_rsp (scratch)
    mov rsp, [gs:8]                 ; per_cpu_t.kernel_rsp
    push qword 0x1B                 ; ss
    push qword [gs:0]               ; rsp
    push r11                        ; rflags
    push qword 0x23                 ; cs
    push rcx                        ; rip
    push qword 0                    ; error_code
    push rax                        ; vector = syscall number
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    sti                             ; syscalls run with interrupts on
    call kernel_lock_acquire        ; kernel code runs under the kernel lock (docs/kernel/scheduler.md)
    mov rdi, rsp
    call syscall_handle             ; void syscall_handle(trap_frame_t *frame)
    ; fall through

; Restores a trap_frame_t at RSP and returns to the interrupted context.
; Returns to ring 3 drop the kernel lock and take a pending reschedule first.
trap_return:
    test qword [rsp + TRAP_FRAME_CS_OFFSET], 3
    jz .restore
    call scheduler_return_to_user   ; returns with interrupts off
.restore:
    cli
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                     ; vector + error_code
    test qword [rsp + 8], 3         ; returning to ring 3?
    jz .kernel_return
    swapgs
.kernel_return:
    iretq

; linux_enter_userspace(rip, rsp, rflags): first entry of a PE or Mach-O thread.
linux_enter_userspace:
    push rdi
    push rsi
    push rdx
    call kernel_lock_release_all    ; user mode runs without the kernel lock
    pop rdx
    pop rsi
    pop rdi
    push qword 0x1B                 ; SS  = user SS  (0x18 | RPL=3)
    push rsi                        ; RSP = user RSP
    push rdx                        ; RFLAGS
    push qword 0x23                 ; CS  = user CS  (0x20 | RPL=3)
    push rdi                        ; RIP = user entry point
    cli                             ; no interrupt between swapgs and iretq
    swapgs                          ; switch to user GS
    iretq                           ; enter ring 3

section .note.GNU-stack noalloc noexec nowrite progbits
