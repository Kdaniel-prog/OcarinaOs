/* hal/cpu/tlb.c — TLB shootdown: an IPI to every busy CPU, each one compares its CR3; see docs/scheduler.md. */
#include "tlb.h"
#include "idt.h"
#include "local_apic.h"
#include "per_cpu.h"
#include "spinlock.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

#define FLUSH_ALL_ADDRESS UINT64_MAX   /* shootdown_address value: drop every non-global entry */
#define EVERY_PAGEMAP     0            /* shootdown_pagemap value: a kernel-half change, every CPU flushes */

static spinlock_t shootdown_lock = SPINLOCK_INITIALIZER;
static volatile uint64_t shootdown_pagemap;
static volatile uint64_t shootdown_address;
static volatile uint32_t shootdown_pending;

static uint64_t current_pagemap(void) {
    uint64_t control_register_3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(control_register_3));
    return control_register_3 & VMM_ADDRESS_MASK;
}

static void invalidate_page(uint64_t address) {
    if (address == FLUSH_ALL_ADDRESS) __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    else __asm__ volatile("invlpg (%0)" :: "r"(address) : "memory");
}

static void shootdown_interrupt(void *context) {
    (void)context;
    if (shootdown_pagemap == EVERY_PAGEMAP || current_pagemap() == shootdown_pagemap) invalidate_page(shootdown_address);
    __atomic_fetch_sub(&shootdown_pending, 1, __ATOMIC_RELEASE);
}

void tlb_initialize(void) {
    idt_register_handler(IDT_VECTOR_TLB_SHOOTDOWN, shootdown_interrupt, NULL);
}

/* Idle CPUs run on the kernel page map and reload CR3 before they run a thread, so they are skipped for user
   address spaces. The initiator waits with interrupts on, so two CPUs that shoot down at once still answer each other. */
static void shootdown(uint64_t pagemap, uint64_t address) {
    if (pagemap == EVERY_PAGEMAP || current_pagemap() == pagemap) invalidate_page(address);
    per_cpu_t *self = per_cpu_current();
    if (per_cpu_online_mask == (1ULL << self->index)) return;
    spinlock_acquire(&shootdown_lock);
    shootdown_pagemap = pagemap;
    shootdown_address = address;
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

void tlb_shootdown_page(uint64_t pagemap, uint64_t address) { shootdown(pagemap, address); }
void tlb_shootdown_all(uint64_t pagemap) { shootdown(pagemap, FLUSH_ALL_ADDRESS); }
void tlb_shootdown_kernel(void) { shootdown(EVERY_PAGEMAP, FLUSH_ALL_ADDRESS); }
