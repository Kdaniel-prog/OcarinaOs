; kernel/arch/x86_64/irq.asm — interrupt and exception entry stubs; both build a trap_frame_t (kernel/hal/cpu/trap_frame.h).
bits 64
section .text

TRAP_FRAME_DEVICE_INTERRUPT equ -1     ; error_code of device interrupt frames (syscalls use 0)
TRAP_FRAME_CS_OFFSET        equ 144    ; 15 registers, vector, error_code, RIP, then CS
TRAP_FRAME_VECTOR_OFFSET    equ 120
EXCEPTION_NMI               equ 2
EXCEPTION_DOUBLE_FAULT      equ 8
EXCEPTION_PAGE_FAULT        equ 14
EXCEPTION_MACHINE_CHECK     equ 18

extern trap_return
extern user_access_smap_enabled

; Handlers never inherit RFLAGS.AC (user mode or a user-copy helper may have set it), so SMAP stays enforced.
%macro user_access_close 0
    test byte [rel user_access_smap_enabled], 1
    jz %%done
    clac
%%done:
%endmacro

; ── Device interrupts (vectors 32-255) ─────────────────────────────────────────
; Each stub pushes the marker and its vector. A full frame lets the way back to user mode deliver signals and reschedule.
extern interrupt_dispatch
extern sched_user_interrupt_return

%macro interrupt_stub 1
interrupt_stub_%1:
    push qword TRAP_FRAME_DEVICE_INTERRUPT
    push qword %1
    jmp interrupt_common
%endmacro

%assign vector 32
%rep 224
interrupt_stub vector
%assign vector vector + 1
%endrep

; Stack on entry: [rsp] = vector, [rsp+8] = marker, [rsp+16] = RIP, [rsp+24] = CS, then RFLAGS, RSP, SS.
interrupt_common:
    test qword [rsp + 24], 3
    jz .kernel_entry
    swapgs                      ; from ring 3: GS.base <- per-CPU data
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
    cld
    user_access_close
    mov rdi, rsp
    call interrupt_dispatch     ; void interrupt_dispatch(trap_frame_t *frame)
    test qword [rsp + TRAP_FRAME_CS_OFFSET], 3
    jz trap_return
    mov rdi, rsp
    call sched_user_interrupt_return
    jmp trap_return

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

extern exception_dispatch       ; void exception_dispatch(trap_frame_t *frame, uint64_t fault_address)
extern kernel_lock_acquire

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

; Common exception entry: completes a trap_frame_t (kernel/hal/cpu/trap_frame.h) and calls exception_dispatch(frame).
; The stub pushed error_code and vector; the CPU pushed rip, cs, rflags, rsp, ss.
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
    cld
    user_access_close
    mov rbx, cr2                    ; read before anything can block: another thread's fault would overwrite CR2
    test qword [rsp + TRAP_FRAME_CS_OFFSET], 3
    jz .dispatch
    mov rax, [rsp + TRAP_FRAME_VECTOR_OFFSET]
    cmp rax, EXCEPTION_PAGE_FAULT   ; the Linux hook resolves most page faults without the kernel lock
    je .dispatch
    cmp rax, EXCEPTION_NMI          ; NMI, #DF and #MC are fatal and never sleep on the kernel lock
    je .dispatch
    cmp rax, EXCEPTION_DOUBLE_FAULT
    je .dispatch
    cmp rax, EXCEPTION_MACHINE_CHECK
    je .dispatch
    call kernel_lock_acquire        ; user-mode exceptions run personality code (signals)
.dispatch:
    mov rdi, rsp
    mov rsi, rbx
    call exception_dispatch         ; returns only if the fault was resolved
    jmp trap_return

; ── NMI (vector 2) ────────────────────────────────────────────────────────────
; It may hit between swapgs and a stack switch, so it trusts MSR_GS_BASE, not CS, and never reschedules (docs/kernel/logging.md).
MSR_GS_BASE equ 0xC0000101
extern nmi_dispatch             ; void nmi_dispatch(trap_frame_t *frame)

global nmi_entry
nmi_entry:
    push qword 0                ; error code
    push qword 2                ; vector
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
    cld
    xor ebx, ebx                ; rbx = 1 when this entry swapped GS (callee-saved across the call)
    mov ecx, MSR_GS_BASE
    rdmsr
    test edx, edx
    js .kernel_gs
    swapgs
    mov ebx, 1
.kernel_gs:
    mov rdi, rsp
    call nmi_dispatch
    test ebx, ebx
    jz .restore
    swapgs
.restore:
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
    pop rax
    add rsp, 16                 ; vector and error code
    iretq

section .note.GNU-stack noalloc noexec nowrite progbits
