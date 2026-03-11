#pragma once
#include <stdint.h>

/* macOS uses SYSCALL instruction with syscall number in RAX.
   BSD syscalls: rax = syscall_nr (positive), args in rdi rsi rdx r10 r8 r9
   Mach traps:   rax = negative (e.g. -26 = mach_msg)
   We reuse the same LSTAR entry point but check personality.        */

void     mach_syscall_init(void);
int64_t  mach_dispatch(uint64_t nr,
                       uint64_t a1, uint64_t a2, uint64_t a3,
                       uint64_t a4, uint64_t a5, uint64_t a6);
