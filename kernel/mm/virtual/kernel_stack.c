/* kernel/mm/virtual/kernel_stack.c — kernel stack slots with guard pages; freed slots are reused after a batched TLB shootdown. */
#include "kernel_stack.h"
#include "vmm.h"
#include "mm/physical/pmm.h"
#include "hal/cpu/spinlock.h"
#include "hal/cpu/smp/tlb.h"
#include <stddef.h>

#define AREA_BASE        0xFFFFFE0000000000ULL   /* PML4 entry 508, used by nothing else */
#define GUARD_PAGES      4                       /* 16 KiB: a large stack frame still lands in the guard */
#define SLOT_SIZE        ((GUARD_PAGES + KERNEL_STACK_PAGES) * VMM_PAGE_SIZE)
#define SLOT_COUNT       32768                   /* 1 GiB of address space */
#define BITMAP_WORDS     (SLOT_COUNT / 64)
#define QUARANTINE_SLOTS 32                      /* one shootdown per 32 freed stacks */
#define STACK_PAGE_FLAGS (VMM_PRESENT | VMM_WRITABLE | VMM_NX)

static uint64_t   slot_bitmap[BITMAP_WORDS];     /* set: allocated or waiting in quarantine */
static uint32_t   quarantine[QUARANTINE_SLOTS];
static uint32_t   quarantine_count;
static uint32_t   search_word;
static spinlock_t stack_lock = SPINLOCK_INITIALIZER;
volatile int      kernel_stack_overflow_expected;

static uint64_t slot_stack_base(uint32_t slot) { return AREA_BASE + (uint64_t)slot * SLOT_SIZE + GUARD_PAGES * VMM_PAGE_SIZE; }

void kernel_stack_initialize(void) {
    vmm_get_pte(kernel_pagemap, AREA_BASE, 1);
}

/* Next-fit search, so a freed slot is not the first one handed out again. */
static int64_t slot_claim(void) {
    for (uint32_t step = 0; step < BITMAP_WORDS; step++) {
        uint32_t word = (search_word + step) % BITMAP_WORDS;
        if (slot_bitmap[word] == UINT64_MAX) continue;
        uint32_t bit = (uint32_t)__builtin_ctzll(~slot_bitmap[word]);
        slot_bitmap[word] |= 1ULL << bit;
        search_word = word;
        return (int64_t)word * 64 + bit;
    }
    return -1;
}

/* Unmaps the slot's pages and frees them; only a reused slot could reach them through a stale TLB entry. */
static void slot_unmap(uint32_t slot) {
    uint64_t base = slot_stack_base(slot);
    for (uint64_t page = 0; page < KERNEL_STACK_PAGES; page++) {
        uint64_t *entry = vmm_get_pte(kernel_pagemap, base + page * VMM_PAGE_SIZE, 0);
        if (!entry || !(*entry & VMM_PRESENT)) continue;
        uint64_t physical = *entry & VMM_ADDRESS_MASK;
        *entry = 0;
        pmm_free((void *)physical);
    }
}

/* Called without the lock and with interrupts on: every CPU drops its stale entries, then the slots are free again. */
static void quarantine_flush(const uint32_t *slots, uint32_t count) {
    tlb_shootdown_kernel();
    uint64_t flags = spinlock_acquire_save(&stack_lock);
    for (uint32_t index = 0; index < count; index++) slot_bitmap[slots[index] / 64] &= ~(1ULL << (slots[index] % 64));
    spinlock_release_restore(&stack_lock, flags);
}

static void slot_release(uint32_t slot) {
    uint32_t flushed[QUARANTINE_SLOTS];
    uint32_t flushed_count = 0;
    uint64_t flags = spinlock_acquire_save(&stack_lock);
    slot_unmap(slot);
    quarantine[quarantine_count++] = slot;
    if (quarantine_count == QUARANTINE_SLOTS) {
        for (; flushed_count < quarantine_count; flushed_count++) flushed[flushed_count] = quarantine[flushed_count];
        quarantine_count = 0;
    }
    spinlock_release_restore(&stack_lock, flags);
    if (flushed_count) quarantine_flush(flushed, flushed_count);
}

void *kernel_stack_allocate(void) {
    uint64_t flags = spinlock_acquire_save(&stack_lock);
    int64_t slot = slot_claim();
    int mapped = slot >= 0;
    uint64_t base = mapped ? slot_stack_base((uint32_t)slot) : 0;
    for (uint64_t page = 0; mapped && page < KERNEL_STACK_PAGES; page++) {
        void *physical = pmm_alloc();
        if (physical) vmm_map_page(kernel_pagemap, base + page * VMM_PAGE_SIZE, (uint64_t)physical, STACK_PAGE_FLAGS);
        else mapped = 0;
    }
    spinlock_release_restore(&stack_lock, flags);
    if (mapped) return (void *)(base + KERNEL_STACK_SIZE);
    if (slot >= 0) slot_release((uint32_t)slot);
    return NULL;
}

void kernel_stack_free(void *stack_top) {
    slot_release((uint32_t)(((uint64_t)stack_top - KERNEL_STACK_SIZE - AREA_BASE) / SLOT_SIZE));
}

int kernel_stack_guard_hit(uint64_t address) {
    if (address < AREA_BASE || address >= AREA_BASE + (uint64_t)SLOT_COUNT * SLOT_SIZE) return 0;
    return (address - AREA_BASE) % SLOT_SIZE < GUARD_PAGES * VMM_PAGE_SIZE;
}
