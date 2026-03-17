#pragma once
#include <stdint.h>

// Per-CPU data block – accessed from NASM via the GS segment register.
// The layout is fixed: offsets must match the assembly in hal/syscall.asm.
//   [gs:0]  = user_rsp    – user RSP saved on every syscall entry
//   [gs:8]  = kernel_rsp  – kernel RSP loaded on every syscall entry
//   [gs:16] = user_rip    – user RIP (RCX) saved on every syscall entry
//   [gs:24] = user_rflags – user RFLAGS (R11) saved on every syscall entry
typedef struct __attribute__((packed)) {
    uint64_t user_rsp;      // +0
    uint64_t kernel_rsp;    // +8
    uint64_t user_rip;      // +16  — captured for fork()
    uint64_t user_rflags;   // +24  — captured for fork()
} per_cpu_t;

extern per_cpu_t per_cpu_data;
