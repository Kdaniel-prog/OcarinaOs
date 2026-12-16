; kernel/arch/x86_64/smp_entry.asm — first instructions of an application processor, jumped to by Limine.
bits 64
section .text

global smp_application_processor_entry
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

section .note.GNU-stack noalloc noexec nowrite progbits
