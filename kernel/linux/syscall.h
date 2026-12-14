#pragma once
#include <stdint.h>
#include "cpu/trap_frame.h"

/* Fills the Linux syscall table; the SYSCALL MSRs are set per CPU by cpu_initialize_current(). */
void linux_syscall_init(void);

/* Called from hal/cpu/syscall.asm with the saved user registers; the result goes to frame->rax. */
void syscall_handle(trap_frame_t *frame);

/* Runs a registered Linux syscall from kernel code (io_uring operations); number must be one the table fills. */
int64_t linux_syscall_invoke(uint64_t number, const uint64_t arguments[6]);

/* First ring-3 entry of PE and Mach-O threads (hal/cpu/syscall.asm). */
void linux_enter_userspace(uint64_t rip, uint64_t rsp, uint64_t rflags);
