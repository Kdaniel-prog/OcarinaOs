#pragma once
#include <stdint.h>
#include "hal/cpu/trap_frame.h"

/* Fills the Linux syscall table; the SYSCALL MSRs are set per CPU by cpu_initialize_current(). */
void linux_syscall_init(void);

/* Called from kernel/arch/x86_64/syscall.asm with the saved user registers; the result goes to frame->rax. */
void syscall_handle(trap_frame_t *frame);

/* First ring-3 entry of PE and Mach-O threads (kernel/arch/x86_64/syscall.asm). */
void linux_enter_userspace(uint64_t rip, uint64_t rsp, uint64_t rflags);
