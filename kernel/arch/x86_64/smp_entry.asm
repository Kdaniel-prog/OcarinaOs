; kernel/arch/x86_64/smp_entry.asm — first instructions of an application processor, jumped to by Limine.
bits 64
section .text

global smp_application_processor_entry
global smp_application_processor_restart
extern smp_application_processor_main

; rdi = struct limine_smp_info *; extra_argument (+24) points to the CPU's start block, whose first field is its stack top.
smp_application_processor_entry:
    mov rax, [rdi + 24]
    mov rsp, [rax]
    xor ebp, ebp
    mov rdi, rax
    call smp_application_processor_main
.park:
    cli
    hlt
    jmp .park

; The real-mode trampoline jumps here with rdi = the CPU's start block when the CPU comes back online (smp_cpu_online).
smp_application_processor_restart:
    mov rsp, [rdi]
    xor ebp, ebp
    call smp_application_processor_main
    jmp smp_application_processor_entry.park

section .note.GNU-stack noalloc noexec nowrite progbits
