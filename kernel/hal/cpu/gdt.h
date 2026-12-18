#pragma once
#include <stdint.h>

// GDT segment selectors
#define GDT_KERNEL_CS  0x08   // ring 0, 64-bit code
#define GDT_KERNEL_SS  0x10   // ring 0, data
#define GDT_USER_SS    0x18   // ring 3, data  (must come before USER_CS for SYSRET)
#define GDT_USER_CS    0x20   // ring 3, 64-bit code
#define GDT_TSS        0x28   // 64-bit TSS descriptor (16 bytes)

// Interrupt stack table slots: these exceptions always switch to a per-CPU stack of their own (docs/kernel/kernel-hardening.md).
#define GDT_IST_DOUBLE_FAULT  1
#define GDT_IST_NMI           2
#define GDT_IST_MACHINE_CHECK 3
#define GDT_IST_STACK_COUNT   3

// Build and load the GDT (five segments + TSS) of one CPU; the bootstrap CPU is index 0.
void gdt_initialize_cpu(uint32_t cpu_index);

// Update a CPU's TSS.RSP0 – called on every context switch to the new thread's kernel stack.
void gdt_set_tss_rsp0(uint32_t cpu_index, uint64_t rsp0);
