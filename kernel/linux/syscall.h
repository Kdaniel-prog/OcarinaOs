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

// Like linux_enter_userspace but sets rax=0 before iretq (fork child return).
// Defined in hal/cpu/syscall.asm.
void linux_fork_enter_userspace(uint64_t rip, uint64_t rsp, uint64_t rflags);

// Register an ELF binary in the exec table (used by sys_execve).
// Must be called from kmain() after the module is loaded.
void exec_register(const char *name, const void *data, uint64_t size);
