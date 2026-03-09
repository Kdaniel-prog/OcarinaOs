; ISR stubs for all 256 IDT vectors
; Each stub pushes vector + error code, then jumps to isr_common_entry

bits 64
section .text

extern isr_common_handler

; Common entry: registers already pushed by stub
isr_common_entry:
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

    mov rdi, rsp        ; pointer to interrupt_frame_t
    call isr_common_handler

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

    add rsp, 16         ; pop vector + error code
    iretq

; Macro: ISR without error code (push dummy 0)
%macro ISR_NO_ERR 1
isr_%1:
    push qword 0        ; dummy error code
    push qword %1       ; vector number
    jmp isr_common_entry
%endmacro

; Macro: ISR with error code (CPU pushes it automatically)
%macro ISR_ERR 1
isr_%1:
    push qword %1       ; vector number
    jmp isr_common_entry
%endmacro

; CPU exceptions (0–31)
ISR_NO_ERR  0   ; Divide by zero
ISR_NO_ERR  1   ; Debug
ISR_NO_ERR  2   ; NMI
ISR_NO_ERR  3   ; Breakpoint
ISR_NO_ERR  4   ; Overflow
ISR_NO_ERR  5   ; Bound range exceeded
ISR_NO_ERR  6   ; Invalid opcode
ISR_NO_ERR  7   ; Device not available
ISR_ERR     8   ; Double fault
ISR_NO_ERR  9
ISR_ERR     10  ; Invalid TSS
ISR_ERR     11  ; Segment not present
ISR_ERR     12  ; Stack-segment fault
ISR_ERR     13  ; General protection fault
ISR_ERR     14  ; Page fault
ISR_NO_ERR  15
ISR_NO_ERR  16  ; x87 FP exception
ISR_ERR     17  ; Alignment check
ISR_NO_ERR  18  ; Machine check
ISR_NO_ERR  19  ; SIMD FP exception
%assign i 20
%rep 12
ISR_NO_ERR i
%assign i i+1
%endrep

; IRQs (32–47) and rest (48–255)
%assign i 32
%rep 224
ISR_NO_ERR i
%assign i i+1
%endrep

; Table of stub pointers (exported to C)
section .rodata
global isr_stubs
isr_stubs:
%assign i 0
%rep 256
    dq isr_%+i
%assign i i+1
%endrep
