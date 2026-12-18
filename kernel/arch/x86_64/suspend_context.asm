; kernel/arch/x86_64/suspend_context.asm — the sleeping CPU's registers across S3, offsets as cpu_suspend_context_t (docs/drivers/sleep.md).
bits 64
section .text

CONTEXT_RBX          equ 0
CONTEXT_RBP          equ 8
CONTEXT_R12          equ 16
CONTEXT_R13          equ 24
CONTEXT_R14          equ 32
CONTEXT_R15          equ 40
CONTEXT_STACK        equ 48
CONTEXT_RETURN       equ 56
CONTEXT_PAGE_MAP     equ 64

global cpu_suspend_save
global cpu_suspend_resume_entry

; rdi = context. Returns 0 now and 1 when the CPU comes back through cpu_suspend_resume_entry (like setjmp).
cpu_suspend_save:
    mov [rdi + CONTEXT_RBX], rbx
    mov [rdi + CONTEXT_RBP], rbp
    mov [rdi + CONTEXT_R12], r12
    mov [rdi + CONTEXT_R13], r13
    mov [rdi + CONTEXT_R14], r14
    mov [rdi + CONTEXT_R15], r15
    lea rax, [rsp + 8]
    mov [rdi + CONTEXT_STACK], rax
    mov rax, [rsp]
    mov [rdi + CONTEXT_RETURN], rax
    mov rax, cr3
    mov [rdi + CONTEXT_PAGE_MAP], rax
    xor eax, eax
    ret

; The real-mode trampoline jumps here with rdi = context, on its own page map and GDT, without an IDT, interrupts off.
cpu_suspend_resume_entry:
    mov rax, [rdi + CONTEXT_PAGE_MAP]
    mov cr3, rax
    mov rbx, [rdi + CONTEXT_RBX]
    mov rbp, [rdi + CONTEXT_RBP]
    mov r12, [rdi + CONTEXT_R12]
    mov r13, [rdi + CONTEXT_R13]
    mov r14, [rdi + CONTEXT_R14]
    mov r15, [rdi + CONTEXT_R15]
    mov rsp, [rdi + CONTEXT_STACK]
    mov eax, 1
    jmp [rdi + CONTEXT_RETURN]

section .note.GNU-stack noalloc noexec nowrite progbits
