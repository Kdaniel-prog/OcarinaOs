; Minimal IRQ handlers – NASM, no C dependency
bits 64
section .text

; IRQ0 – PIT timer (vector 32)
; Sends EOI, increments tick counter, iretq. No C calls.
global irq0_handler
extern tick_count

irq0_handler:
    push rax
    inc qword [rel tick_count]  ; atomic-enough for single-core
    mov al, 0x20
    out 0x20, al                ; EOI to master PIC
    pop rax
    iretq
