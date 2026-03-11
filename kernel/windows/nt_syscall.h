#pragma once
#include <stdint.h>

// Initialize the NT syscall table.
void nt_syscall_init(void);

// Dispatch an NT syscall.
// Args arrive in Linux register order (as rearranged by hal/syscall.asm):
//   a1=orig_rdi, a2=orig_rsi, a3=orig_rdx, a4=orig_r10, a5=orig_r8, a6=orig_r9
//
// NT calling convention on x64: arg1=r10, arg2=rdx, arg3=r8, arg4=r9
// So the mapping is:  NT_a1=a4, NT_a2=a3, NT_a3=a5, NT_a4=a6
int64_t nt_dispatch(uint64_t nr,
                    uint64_t a1, uint64_t a2, uint64_t a3,
                    uint64_t a4, uint64_t a5, uint64_t a6);
