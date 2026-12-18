; kernel/arch/x86_64/user_copy.asm — the only kernel code that touches user memory (see docs/kernel/kernel-hardening.md).
; A fault on a marked instruction jumps to its fixup through the exception table (exception_table.c).
bits 64
default rel
section .exception_table progbits alloc noexec write align=8
section .text

global user_copy_bytes
global user_clear_bytes
global user_copy_string
global user_compare_exchange_bytes4
extern user_access_smap_enabled

; Records "a fault at %1 continues at %2"; exception_table_initialize sorts the entries at boot.
%macro exception_table_entry 2
section .exception_table
    dq %1, %2
section .text
%endmacro

; STAC/CLAC raise #UD on CPUs without SMAP, so they run only when CR4.SMAP is on.
%macro user_access_begin 0
    test byte [user_access_smap_enabled], 1
    jz %%done
    stac
%%done:
%endmacro

%macro user_access_end 0
    test byte [user_access_smap_enabled], 1
    jz %%done
    clac
%%done:
%endmacro

; uint64_t user_copy_bytes(void *destination, const void *source, uint64_t length): returns the bytes not copied.
user_copy_bytes:
    mov rcx, rdx
    user_access_begin
.copy:
    rep movsb
    user_access_end
    xor eax, eax
    ret
.fault:
    user_access_end
    mov rax, rcx                    ; RCX counts the bytes rep movsb still had to move
    ret
exception_table_entry user_copy_bytes.copy, user_copy_bytes.fault

; uint64_t user_clear_bytes(void *destination, uint64_t length): returns the bytes not cleared.
user_clear_bytes:
    mov rcx, rsi
    xor eax, eax
    user_access_begin
.clear:
    rep stosb
    user_access_end
    xor eax, eax
    ret
.fault:
    user_access_end
    mov rax, rcx
    ret
exception_table_entry user_clear_bytes.clear, user_clear_bytes.fault

; int64_t user_copy_string(char *destination, const char *source, uint64_t capacity):
; string length without the NUL, capacity if no NUL came first, -1 on a fault.
user_copy_string:
    xor eax, eax
    user_access_begin
.next:
    cmp rax, rdx
    je .done
.load:
    movzx ecx, byte [rsi + rax]
    mov [rdi + rax], cl
    test ecx, ecx
    jz .done
    inc rax
    jmp .next
.done:
    user_access_end
    ret
.fault:
    user_access_end
    mov rax, -1
    ret
exception_table_entry user_copy_string.load, user_copy_string.fault

; int user_compare_exchange_bytes4(uint32_t *word, uint32_t *expected, uint32_t desired):
; lock cmpxchg; *expected receives the old value; 0, or -1 on a fault.
user_compare_exchange_bytes4:
    mov eax, [rsi]
    user_access_begin
.exchange:
    lock cmpxchg [rdi], edx
    user_access_end
    mov [rsi], eax
    xor eax, eax
    ret
.fault:
    user_access_end
    mov eax, -1
    ret
exception_table_entry user_compare_exchange_bytes4.exchange, user_compare_exchange_bytes4.fault

section .note.GNU-stack noalloc noexec nowrite progbits
