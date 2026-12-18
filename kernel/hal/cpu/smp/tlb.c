/* kernel/hal/cpu/smp/tlb.c — TLB shootdown: an IPI to every busy CPU, each one compares its CR3; see docs/kernel/scheduler.md. */
#include "tlb.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/interrupts/local_apic.h"
#include "per_cpu.h"
#include "hal/cpu/spinlock.h"
#include "mm/virtual/vmm.h"
#include <stddef.h>

#define EVERY_PAGEMAP     0            /* shootdown_pagemap value: a kernel-half change, every CPU flushes */
#define SINGLE_PAGE_FLUSH_CEILING (33 * VMM_PAGE_SIZE)   /* Linux tlb_single_page_flush_ceiling: above it a full flush is cheaper */

static spinlock_t shootdown_lock = SPINLOCK_INITIALIZER;
static volatile uint64_t shootdown_pagemap;
static volatile uint64_t shootdown_start;
static volatile uint64_t shootdown_end;
static volatile uint32_t shootdown_pending;

static uint64_t current_pagemap(void) {
    uint64_t control_register_3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(control_register_3));
    return control_register_3 & VMM_ADDRESS_MASK;
}

static void invalidate_range(uint64_t start, uint64_t end) {
    if (end - start > SINGLE_PAGE_FLUSH_CEILING) {
        __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
        return;
    }
    for (uint64_t address = start; address < end; address += VMM_PAGE_SIZE)
        __asm__ volatile("invlpg (%0)" :: "r"(address) : "memory");
}

static void shootdown_interrupt(void *context) {
    (void)context;
    if (shootdown_pagemap == EVERY_PAGEMAP || current_pagemap() == shootdown_pagemap)
        invalidate_range(shootdown_start, shootdown_end);
    __atomic_fetch_sub(&shootdown_pending, 1, __ATOMIC_RELEASE);
}

void tlb_initialize(void) {
    idt_register_handler(IDT_VECTOR_TLB_SHOOTDOWN, shootdown_interrupt, NULL);
}

/* Skips idle CPUs (kernel page map); waits with interrupts on, so two CPUs that shoot down at once answer each other. */
static void shootdown(uint64_t pagemap, uint64_t start, uint64_t end) {
    if (pagemap == EVERY_PAGEMAP || current_pagemap() == pagemap) invalidate_range(start, end);
    per_cpu_t *self = per_cpu_current();
    if (per_cpu_online_mask == (1ULL << self->index)) return;
    spinlock_acquire(&shootdown_lock);
    shootdown_pagemap = pagemap;
    shootdown_start = start;
    shootdown_end = end;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t targets = 0;
    uint32_t target_count = 0;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        if (cpu == self->index || !(per_cpu_online_mask & (1ULL << cpu))) continue;
        if (pagemap != EVERY_PAGEMAP && per_cpu_blocks[cpu].idle) continue;
        targets |= 1ULL << cpu;
        target_count++;
    }
    __atomic_store_n(&shootdown_pending, target_count, __ATOMIC_SEQ_CST);
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++)
        if (targets & (1ULL << cpu)) local_apic_send_ipi(per_cpu_blocks[cpu].local_apic_id, IDT_VECTOR_TLB_SHOOTDOWN);
    while (__atomic_load_n(&shootdown_pending, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    spinlock_release(&shootdown_lock);
}

/* A shootdown holds the lock while it waits for its targets, so interrupts stay open while this CPU waits for the lock. */
void tlb_leave_current_cpu(void) {
    uint64_t bit = 1ULL << per_cpu_current()->index;
    while (!spinlock_try_acquire(&shootdown_lock)) __asm__ volatile("sti; pause; cli");
    __atomic_and_fetch(&per_cpu_online_mask, ~bit, __ATOMIC_SEQ_CST);
    spinlock_release(&shootdown_lock);
}

void tlb_shootdown_range(uint64_t pagemap, uint64_t start, uint64_t end) { shootdown(pagemap, start, end); }
void tlb_shootdown_all(uint64_t pagemap) { shootdown(pagemap, 0, UINT64_MAX); }
void tlb_shootdown_kernel_range(uint64_t start, uint64_t end) { shootdown(EVERY_PAGEMAP, start, end); }
void tlb_shootdown_kernel(void) { shootdown(EVERY_PAGEMAP, 0, UINT64_MAX); }
