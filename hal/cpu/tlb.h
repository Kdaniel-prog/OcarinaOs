/* hal/cpu/tlb.h — TLB shootdown across CPUs (see docs/scheduler.md). */
#pragma once
#include <stdint.h>

/* Registers the shootdown IPI handler; once at boot. */
void tlb_initialize(void);
/* Invalidate one page of an address space on every CPU that may cache it, and wait until they have. */
void tlb_shootdown_page(uint64_t pagemap, uint64_t address);
/* Same for every user page of the address space (fork marking the parent's pages copy-on-write). */
void tlb_shootdown_all(uint64_t pagemap);
/* Drop every non-global TLB entry on every online CPU, idle ones included (unmapped kernel stacks). */
void tlb_shootdown_kernel(void);
