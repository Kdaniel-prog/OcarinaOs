; kernel/core/kexec/kexec_relocate.asm — Linux relocate_kernel_64.S: runs from the kexec control page on the identity map (docs/kernel/crash-capture.md).
bits 64
default rel

IND_DESTINATION  equ 0x1
IND_INDIRECTION  equ 0x2
IND_DONE         equ 0x4
IND_SOURCE       equ 0x8
CODE_SELECTOR    equ 0x10        ; __KERNEL_CS
DATA_SELECTOR    equ 0x18        ; __KERNEL_DS
CR4_KEPT_BITS    equ (1 << 5) | (1 << 12)                       ; PAE, LA57
CR0_CLEARED_BITS equ (1 << 18) | (1 << 16) | (1 << 3) | (1 << 2) ; AM, WP, TS, EM
CR0_SET_BITS     equ (1 << 31) | 1                              ; PG, PE

section .text
global kexec_relocate_start
global kexec_relocate_end

kexec_relocate_start:               ; rdi = first entry page, rsi = entry point, rdx = stack top (all physical)
    mov rsp, rdx
    mov r15, rsi
    lea rax, [gdt]
    mov [gdt_descriptor + 2], rax
    lgdt [gdt_descriptor]
    lea rax, [.segments_loaded]
    push CODE_SELECTOR
    push rax
    o64 retf
.segments_loaded:
    mov eax, DATA_SELECTOR
    mov ds, ax
    mov es, ax
    mov ss, ax
    lidt [null_idt]                 ; a fault from here on resets the machine instead of entering the old kernel
    mov rax, cr4
    and rax, CR4_KEPT_BITS
    mov cr4, rax
    mov rax, cr0
    and rax, ~CR0_CLEARED_BITS
    mov ecx, CR0_SET_BITS
    or rax, rcx
    mov cr0, rax
    cld
    mov rbx, rdi
.next_entry:
    mov rax, [rbx]
    add rbx, 8
    test al, IND_DONE
    jnz .copied
    mov rcx, rax
    and rcx, -4096
    test al, IND_INDIRECTION
    jz .not_indirection
    mov rbx, rcx
    jmp .next_entry
.not_indirection:
    test al, IND_DESTINATION
    jz .not_destination
    mov rdi, rcx
    jmp .next_entry
.not_destination:
    test al, IND_SOURCE
    jz .next_entry
    mov rsi, rcx
    mov ecx, 512
    rep movsq                       ; rdi moves on to the next destination page
    jmp .next_entry
.copied:
    mov rax, cr3                    ; serializes before running the copied code
    mov cr3, rax
    push r15
    xor eax, eax
    xor ebx, ebx
    xor ecx, ecx
    xor edx, edx
    xor esi, esi
    xor edi, edi
    xor ebp, ebp
    xor r8d, r8d
    xor r9d, r9d
    xor r10d, r10d
    xor r11d, r11d
    xor r12d, r12d
    xor r13d, r13d
    xor r14d, r14d
    xor r15d, r15d
    ret

align 8
gdt:
    dq 0
    dq 0
    dq 0x00AF9A000000FFFF          ; 0x10: 64-bit code
    dq 0x00CF92000000FFFF          ; 0x18: data
gdt_end:
gdt_descriptor:
    dw gdt_end - gdt - 1
    dq 0                            ; filled with the control page address of gdt
null_idt:
    dw 0
    dq 0
kexec_relocate_end:

section .note.GNU-stack noalloc noexec nowrite progbits
