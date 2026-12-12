; hal/irq.asm – Raw NASM interrupt/exception handlers
bits 64
section .text

; ── Device interrupts (vectors 32-255) ─────────────────────────────────────────
; Each stub pushes its vector and jumps to interrupt_common, which calls interrupt_dispatch(vector).
extern interrupt_dispatch

%macro interrupt_stub 1
interrupt_stub_%1:
    push qword %1
    jmp interrupt_common
%endmacro

%assign vector 32
%rep 224
interrupt_stub vector
%assign vector vector + 1
%endrep

; Stack on entry: [rsp] = vector, [rsp+8] = RIP, [rsp+16] = CS, then RFLAGS, RSP, SS.
interrupt_common:
    test qword [rsp + 16], 3
    jz .kernel_entry
    swapgs                      ; from ring 3: GS.base <- per-CPU data
.kernel_entry:
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    cld
    mov rdi, [rsp + 9*8]
    sub rsp, 8                  ; keep the C call 16-byte aligned
    call interrupt_dispatch
    add rsp, 8
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    test qword [rsp + 16], 3
    jz .kernel_exit
    swapgs                      ; back to ring 3: restore the user GS.base
.kernel_exit:
    add rsp, 8
    iretq

section .rodata
global interrupt_stub_table
interrupt_stub_table:
%assign vector 32
%rep 224
    dq interrupt_stub_%+vector
%assign vector vector + 1
%endrep

section .text

; ── CPU exception stubs (vectors 0-31) ────────────────────────────────────────
; Each stub pushes (error_code=0 or real) and the vector number,
; then jumps to isr_common which calls exception_dispatch(frame).
;
; Exceptions that push an error code: 8, 10, 11, 12, 13, 14, 17, 21, 29, 30

extern exception_dispatch       ; void exception_dispatch(trap_frame_t *frame)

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

; Common exception entry: completes a trap_frame_t (hal/cpu/trap_frame.h) and calls exception_dispatch(frame).
; The stub pushed error_code and vector; the CPU pushed rip, cs, rflags, rsp, ss.
extern trap_return

isr_common:
    test qword [rsp + 24], 3        ; came from ring 3?
    jz .kernel_entry
    swapgs                          ; GS.base = per_cpu_data
.kernel_entry:
    push rax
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
    mov rdi, rsp
    call exception_dispatch         ; returns only if the fault was resolved
    jmp trap_return

section .note.GNU-stack noalloc noexec nowrite progbits
