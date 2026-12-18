/* kernel/hal/cpu/smp/real_mode_trampoline.c — fills the real-mode trampoline page for S3 wake and CPU online (see docs/drivers/sleep.md). */
#include "real_mode_trampoline.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "lib/memory.h"
#include <stddef.h>

#define CR4_PHYSICAL_ADDRESS_EXTENSION (1u << 5)
#define EFER_LONG_MODE_ENABLE          (1u << 8)
#define EFER_NO_EXECUTE_ENABLE         (1u << 11)
#define LOWEST_4_GIB_LAST_ADDRESS      0xFFFFFFFFULL
#define CODE_SELECTOR                  0x08

typedef struct __attribute__((packed)) {
    uint16_t gdt_limit;
    uint32_t gdt_address;
    uint32_t long_mode_address;
    uint16_t long_mode_selector;
    uint32_t control_register_4;
    uint32_t page_map;
    uint32_t extended_features;
    uint64_t entry;
    uint64_t stack_top;
    uint64_t argument;
} real_mode_trampoline_parameters_t;

_Static_assert(sizeof(real_mode_trampoline_parameters_t) == 48, "matches the parameter block of real_mode_trampoline.asm");

extern const uint8_t real_mode_trampoline_start[];
extern const uint8_t real_mode_trampoline_end[];
extern const uint8_t real_mode_trampoline_gdt[];
extern const uint8_t real_mode_trampoline_long_mode[];
extern const uint8_t real_mode_trampoline_parameters[];

static uint64_t page_map_tables[3];   /* PML4 below 4 GiB, the PDPT and the PD of the identity-mapped first 2 MiB */

static uint64_t offset_of(const uint8_t *label) { return (uint64_t)(label - real_mode_trampoline_start); }

static uint64_t *table(int level) { return phys_to_virt(page_map_tables[level]); }

/* The kernel half is copied on every prepare: a PML4 entry added since the last sleep is then present too. */
static int page_map_build(void) {
    if (!page_map_tables[0]) {
        page_map_tables[0] = (uint64_t)(uintptr_t)pmm_allocate_below(1, LOWEST_4_GIB_LAST_ADDRESS, MEMORY_TAG);
        page_map_tables[1] = (uint64_t)(uintptr_t)pmm_alloc();
        page_map_tables[2] = (uint64_t)(uintptr_t)pmm_alloc();
        if (!page_map_tables[0] || !page_map_tables[1] || !page_map_tables[2]) { real_mode_trampoline_release(); return 0; }
        memory_zero(table(0), VMM_PAGE_SIZE);
        memory_zero(table(1), VMM_PAGE_SIZE);
        memory_zero(table(2), VMM_PAGE_SIZE);
        table(0)[0] = page_map_tables[1] | VMM_PRESENT | VMM_WRITABLE;
        table(1)[0] = page_map_tables[2] | VMM_PRESENT | VMM_WRITABLE;
        table(2)[0] = VMM_PRESENT | VMM_WRITABLE | VMM_HUGE;
    }
    const uint64_t *kernel = phys_to_virt((uint64_t)kernel_pagemap);
    for (int index = VMM_HIGHER_HALF_FIRST_ENTRY; index < VMM_ENTRIES_PER_TABLE; index++) table(0)[index] = kernel[index];
    return 1;
}

uint64_t real_mode_trampoline_prepare(const real_mode_trampoline_target_t *target) {
    uint64_t page = pmm_real_mode_page();
    if (!page || !page_map_build()) return 0;
    uint8_t *copy = phys_to_virt(page);
    memory_copy(copy, real_mode_trampoline_start, offset_of(real_mode_trampoline_end));
    real_mode_trampoline_parameters_t *parameters = (real_mode_trampoline_parameters_t *)(copy + offset_of(real_mode_trampoline_parameters));
    parameters->gdt_address = (uint32_t)(page + offset_of(real_mode_trampoline_gdt));
    parameters->long_mode_address = (uint32_t)(page + offset_of(real_mode_trampoline_long_mode));
    parameters->long_mode_selector = CODE_SELECTOR;
    parameters->control_register_4 = CR4_PHYSICAL_ADDRESS_EXTENSION;
    parameters->page_map = (uint32_t)page_map_tables[0];
    parameters->extended_features = EFER_LONG_MODE_ENABLE | EFER_NO_EXECUTE_ENABLE;
    parameters->entry = target->entry;
    parameters->stack_top = target->stack_top;
    parameters->argument = target->argument;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return page;
}

void real_mode_trampoline_release(void) {
    for (int level = 0; level < 3; level++) {
        if (page_map_tables[level]) pmm_free((void *)(uintptr_t)page_map_tables[level]);
        page_map_tables[level] = 0;
    }
}
