; kernel/arch/x86_64/real_mode_trampoline.asm — real mode straight to long mode, copied below 1 MiB (docs/drivers/sleep.md).
; Started at offset 0 with CS = page >> 4; the parameters match real_mode_trampoline_parameters_t.
bits 16
section .rodata

CR0_PROTECTION   equ 1 << 0
CR0_EXTENSION    equ 1 << 4
CR0_PAGING       equ 1 << 31
MSR_EFER         equ 0xC0000080
DATA_SELECTOR    equ 0x10
FAST_A20_PORT    equ 0x92
FAST_A20_ENABLE  equ 0x02
FAST_A20_RESET   equ 0x01

global real_mode_trampoline_start
global real_mode_trampoline_end
global real_mode_trampoline_gdt
global real_mode_trampoline_long_mode
global real_mode_trampoline_parameters

align 16
real_mode_trampoline_start:
    cli
    cld
    mov ax, cs
    mov ds, ax
    in al, FAST_A20_PORT
    or al, FAST_A20_ENABLE
    and al, ~FAST_A20_RESET & 0xFF
    out FAST_A20_PORT, al
    o32 lgdt [gdt_descriptor - real_mode_trampoline_start]
    mov eax, [control_register_4 - real_mode_trampoline_start]
    mov cr4, eax
    mov eax, [page_map - real_mode_trampoline_start]
    mov cr3, eax
    mov ecx, MSR_EFER
    mov eax, [extended_features - real_mode_trampoline_start]
    xor edx, edx
    wrmsr
    mov eax, CR0_PAGING | CR0_EXTENSION | CR0_PROTECTION
    mov cr0, eax
    jmp far dword [long_mode_pointer - real_mode_trampoline_start]

bits 64
real_mode_trampoline_long_mode:
    mov eax, DATA_SELECTOR
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor eax, eax
    mov fs, ax
    mov gs, ax
    mov rsp, [rel stack_top]
    mov rdi, [rel argument]
    jmp [rel entry]

align 8
real_mode_trampoline_gdt:
    dq 0
    dq 0x00AF9A000000FFFF           ; 0x08: 64-bit code
    dq 0x00CF92000000FFFF           ; 0x10: data
gdt_end:

align 8
real_mode_trampoline_parameters:
gdt_descriptor:
    dw gdt_end - real_mode_trampoline_gdt - 1
    dd 0                            ; physical address of the GDT copy
long_mode_pointer:
    dd 0                            ; physical address of real_mode_trampoline_long_mode in the copy
    dw 0x08
control_register_4:
    dd 0
page_map:
    dd 0
extended_features:
    dd 0
entry:
    dq 0
stack_top:
    dq 0
argument:
    dq 0
real_mode_trampoline_end:

section .note.GNU-stack noalloc noexec nowrite progbits
