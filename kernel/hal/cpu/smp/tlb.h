/* kernel/hal/cpu/smp/tlb.h — TLB shootdown across CPUs (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>

/* Registers the shootdown IPI handler; once at boot. */
void tlb_initialize(void);
/* Invalidate [start, end) of an address space on every CPU that may cache it, and wait until they have; above 33 pages each CPU flushes everything. */
void tlb_shootdown_range(uint64_t pagemap, uint64_t start, uint64_t end);
/* Same for every user page of the address space (fork marking the parent's pages copy-on-write). */
void tlb_shootdown_all(uint64_t pagemap);
/* Drop every non-global TLB entry on every online CPU, idle ones included (unmapped kernel stacks). */
/* Same for a kernel-half range [start, end) (iounmap). */
void tlb_shootdown_kernel_range(uint64_t start, uint64_t end);
void tlb_shootdown_kernel(void);
/* A CPU going offline leaves per_cpu_online_mask, answering shootdowns already aimed at it; interrupts off. */
void tlb_leave_current_cpu(void);
