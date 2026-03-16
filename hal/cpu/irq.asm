; hal/irq.asm – Raw NASM interrupt/exception handlers
bits 64
section .text

; ── IRQ0: PIT timer (vector 32) ───────────────────────────────────────────────
global irq0_handler
extern tick_count

irq0_handler:
    push rax
    inc qword [rel tick_count]
    mov al, 0x20
    out 0x20, al        ; EOI to master PIC
    pop rax
    iretq

; ── IRQ1: PS/2 Keyboard (vector 33) ───────────────────────────────────────────
global irq1_handler
extern kbd_irq_c

irq1_handler:
    push rax
    push rcx
    push rdx
    push rdi
    push rsi
    push r8
    push r9
    push r10
    push r11
    call kbd_irq_c
    mov al, 0x20
    out 0x20, al        ; EOI to master PIC
    pop r11
    pop r10
    pop r9
    pop r8
    pop rsi
    pop rdi
    pop rdx
    pop rcx
    pop rax
    iretq

; ── IRQ12: PS/2 Mouse (vector 44) ─────────────────────────────────────────────
global irq12_handler
extern mouse_irq_c

irq12_handler:
    push rax
    push rcx
    push rdx
    push rdi
    push rsi
    push r8
    push r9
    push r10
    push r11
    call mouse_irq_c
    mov al, 0x20
    out 0xA0, al        ; EOI to slave PIC
    mov al, 0x20
    out 0x20, al        ; EOI to master PIC
    pop r11
    pop r10
    pop r9
    pop r8
    pop rsi
    pop rdi
    pop rdx
    pop rcx
    pop rax
    iretq

; ── CPU exception stubs (vectors 0-31) ────────────────────────────────────────
; Each stub pushes (error_code=0 or real) and the vector number,
; then jumps to isr_common which calls exception_handler(vector, error_code).
;
; Exceptions that push an error code: 8, 10, 11, 12, 13, 14, 17, 21, 29, 30

extern exception_handler        ; void exception_handler(uint64_t vec, uint64_t err)

%macro isr_noerr 1
global isr_stub_%1
isr_stub_%1:
    push qword 0                ; dummy error code
    push qword %1               ; vector number
    jmp isr_common
%endmacro

%macro isr_err 1
global isr_stub_%1
isr_stub_%1:
    push qword %1               ; vector number (error code already on stack)
    jmp isr_common
%endmacro

isr_noerr 0     ; #DE  Divide by Zero
isr_noerr 1     ; #DB  Debug
isr_noerr 2     ; NMI
isr_noerr 3     ; #BP  Breakpoint
isr_noerr 4     ; #OF  Overflow
isr_noerr 5     ; #BR  Bound Range
isr_noerr 6     ; #UD  Invalid Opcode
isr_noerr 7     ; #NM  Device Not Available
isr_err   8     ; #DF  Double Fault
isr_noerr 9     ; Coprocessor Segment Overrun
isr_err   10    ; #TS  Invalid TSS
isr_err   11    ; #NP  Segment Not Present
isr_err   12    ; #SS  Stack-Segment Fault
isr_err   13    ; #GP  General Protection Fault
isr_err   14    ; #PF  Page Fault
isr_noerr 15    ; reserved
isr_noerr 16    ; #MF  x87 FP Exception
isr_err   17    ; #AC  Alignment Check
isr_noerr 18    ; #MC  Machine Check
isr_noerr 19    ; #XM  SIMD FP Exception
isr_noerr 20    ; #VE  Virtualization Exception
isr_noerr 21    ; #CP  Control Protection (no err on older CPUs)
isr_noerr 22
isr_noerr 23
isr_noerr 24
isr_noerr 25
isr_noerr 26
isr_noerr 27
isr_noerr 28
isr_noerr 29
isr_err   30    ; #SX  Security Exception
isr_noerr 31

; ── Common exception entry ────────────────────────────────────────────────────
; Stack on entry (from ring 0, no privilege change):
;   [rsp+0]   = vector  (pushed by stub)
;   [rsp+8]   = error_code (0 or real, pushed by stub or CPU)
;   [rsp+16]  = rip   (pushed by CPU)
;   [rsp+24]  = cs    (pushed by CPU)
;   [rsp+32]  = rflags (pushed by CPU)
;   [rsp+40]  = rsp   (pushed by CPU, only for ring change)
;   [rsp+48]  = ss    (pushed by CPU, only for ring change)

isr_common:
    ; Save caller-saved registers (we don't restore them – this is a panic handler)
    push rax
    push rcx
    push rdx
    push rdi
    push rsi
    push r8
    push r9
    push r10
    push r11

    ; Stack layout after 9 pushes (frame indices from current RSP):
    ;   [rsp + 9*8 +  0] = vector
    ;   [rsp + 9*8 +  8] = error_code
    ;   [rsp + 9*8 + 16] = faulting RIP  (pushed by CPU)
    ;   [rsp + 9*8 + 24] = CS            (pushed by CPU)
    ;   [rsp + 9*8 + 32] = RFLAGS        (pushed by CPU)
    ;   [rsp + 9*8 + 40] = RSP           (pushed by CPU, always in 64-bit mode)
    ;   [rsp + 9*8 + 48] = SS            (pushed by CPU, always in 64-bit mode)
    mov rdi, [rsp + 9*8]        ; arg1: vector
    mov rsi, [rsp + 9*8 + 8]    ; arg2: error_code
    mov rdx, [rsp + 9*8 + 16]   ; arg3: faulting RIP
    mov rcx, [rsp + 9*8 + 24]   ; arg4: CS (ring level: 0x08 = ring 0, 0x23 = ring 3)

    call exception_handler       ; exception_handler(vec, err, rip, cs)

    ; exception_handler halts – this is never reached
    cli
.hang:
    hlt
    jmp .hang
