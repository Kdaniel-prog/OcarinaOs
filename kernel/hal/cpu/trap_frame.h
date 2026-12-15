#pragma once
#include <stdint.h>

/* Registers saved on the kernel stack by every kernel entry (syscall.asm, irq.asm). */
typedef struct trap_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector;        // exception or interrupt vector, or the syscall number for SYSCALL entries
    uint64_t error_code;    // CPU error code; 0 for SYSCALL entries, -1 for device interrupts (irq.asm)
    uint64_t rip, cs, rflags, rsp, ss;
} trap_frame_t;

#define TRAP_FRAME_USER_MODE(frame) (((frame)->cs & 3) == 3)

/* Pops a trap frame from the stack and returns with IRETQ (syscall.asm). */
void trap_return(void);
