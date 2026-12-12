; kernel/sched/context_switch.asm — thread switch; see docs/scheduler.md.
; context_switch(uint64_t *old_stack_pointer, uint64_t new_stack_pointer, uint64_t new_cr3)
; rdi = where to save the old stack pointer, rsi = new stack pointer, rdx = new CR3.
; The old stack keeps, from the saved pointer up: r15, r14, r13, r12, rbp, rbx, RFLAGS, return address.
; RFLAGS is saved per thread, so no thread inherits the interrupt flag of the thread that switched to it.

bits 64
section .text
global context_switch
global thread_entry_trampoline
extern sched_thread_start
extern thread_exit

context_switch:
    pushfq
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov [rdi], rsp

    ; Threads of one process share CR3: reloading it would only flush the TLB.
    mov rax, cr3
    cmp rax, rdx
    je .same_address_space
    mov cr3, rdx
.same_address_space:

    mov rsp, rsi
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    popfq
    ret

; First return target of a new thread (see sched_prepare_thread_context): rbx = entry function.
thread_entry_trampoline:
    call sched_thread_start         ; finish the switch, take the kernel lock, enable interrupts
    call rbx
    call thread_exit

section .note.GNU-stack noalloc noexec nowrite progbits
