#pragma once
#include <stdint.h>
#include "cpu/trap_frame.h"

/* Sets up SYSCALL (MSRs, GS base) and the Linux syscall table; call after gdt_init(). */
void linux_syscall_init(void);

/* Called from hal/cpu/syscall.asm with the saved user registers; the result goes to frame->rax. */
void syscall_handle(trap_frame_t *frame);

/* SYSCALL entry point and first ring-3 entry of PE and Mach-O threads (hal/cpu/syscall.asm). */
void syscall_entry(void);
void linux_enter_userspace(uint64_t rip, uint64_t rsp, uint64_t rflags);
