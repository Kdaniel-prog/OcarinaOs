#pragma once
#include <stdint.h>

// Set up SYSCALL/SYSRET MSRs, GS base, and the dispatch table.
// Must be called after gdt_init().
void linux_syscall_init(void);

// Central dispatcher – called from hal/syscall.asm.
// Returns the syscall return value (placed in RAX for sysretq).
int64_t syscall_dispatch(uint64_t nr,
                         uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5, uint64_t a6);
