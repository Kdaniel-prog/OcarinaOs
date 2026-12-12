; context_switch(thread_ctx_t *old_ctx, thread_ctx_t *new_ctx, uint64_t new_cr3)
; rdi = old_ctx, rsi = new_ctx, rdx = new_cr3
;
; thread_ctx_t layout:
;   +0  rbx
;   +8  rbp
;   +16 r12
;   +24 r13
;   +32 r14
;   +40 r15
;   +48 rsp

bits 64
section .text
global context_switch
global thread_entry_trampoline
extern sched_thread_start
extern thread_exit

context_switch:
    ; Save callee-saved registers to old context
    mov [rdi + 0],  rbx
    mov [rdi + 8],  rbp
    mov [rdi + 16], r12
    mov [rdi + 24], r13
    mov [rdi + 32], r14
    mov [rdi + 40], r15
    mov [rdi + 48], rsp

    ; Switch page table if new_cr3 is non-zero
    test rdx, rdx
    jz .no_cr3_switch
    mov cr3, rdx
.no_cr3_switch:

    ; Restore callee-saved registers from new context
    mov rbx, [rsi + 0]
    mov rbp, [rsi + 8]
    mov r12, [rsi + 16]
    mov r13, [rsi + 24]
    mov r14, [rsi + 32]
    mov r15, [rsi + 40]
    mov rsp, [rsi + 48]

    ret     ; returns into the new thread's saved RIP (top of its stack)

; First return target of a new thread (see sched_prepare_thread_context): rbx = entry function.
thread_entry_trampoline:
    call sched_thread_start         ; release the scheduler lock, enable interrupts
    call rbx
    call thread_exit

section .note.GNU-stack noalloc noexec nowrite progbits
