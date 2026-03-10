#include "vmm.h"
#include "pmm.h"
#include "../../hal/serial.h"
#include <stddef.h>
#include <stdint.h>

static uint64_t hhdm_off = 0;
pagemap_t *kernel_pagemap = NULL;

// ── Helpers ───────────────────────────────────────────────────────────────────

void *phys_to_virt(uint64_t phys) {
    return (void *)(phys + hhdm_off);
}

uint64_t virt_to_phys(void *virt) {
    return (uint64_t)virt - hhdm_off;
}

// Allocate a zeroed physical page, return its HHDM virtual pointer
static uint64_t *alloc_table(void) {
    uint64_t phys = (uint64_t)pmm_alloc();
    if (!phys) {
        serial_puts("[VMM] FATAL: OOM allocating page table!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    uint64_t *tbl = phys_to_virt(phys);
    for (int i = 0; i < 512; i++) tbl[i] = 0;
    return tbl;
}

// ── Page table index extraction ───────────────────────────────────────────────

static inline uint64_t pml4_idx(uint64_t virt) { return (virt >> 39) & 0x1FF; }
static inline uint64_t pdpt_idx(uint64_t virt)  { return (virt >> 30) & 0x1FF; }
static inline uint64_t pd_idx(uint64_t virt)    { return (virt >> 21) & 0x1FF; }
static inline uint64_t pt_idx(uint64_t virt)    { return (virt >> 12) & 0x1FF; }

// ── Get or create next-level page table ───────────────────────────────────────

static uint64_t *get_or_create(uint64_t *table, uint64_t idx, uint64_t flags) {
    if (table[idx] & VMM_PRESENT) {
        return phys_to_virt(table[idx] & ~0xFFFULL);
    }
    uint64_t *child = alloc_table();
    table[idx] = virt_to_phys(child) | VMM_PRESENT | flags;
    return child;
}

// ── Public API ────────────────────────────────────────────────────────────────

void vmm_map_page(pagemap_t *pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *pml4 = phys_to_virt((uint64_t)pml4_phys);
    uint64_t *pdpt = get_or_create(pml4, pml4_idx(virt), VMM_WRITABLE | VMM_USER);
    uint64_t *pd   = get_or_create(pdpt, pdpt_idx(virt), VMM_WRITABLE | VMM_USER);
    uint64_t *pt   = get_or_create(pd,   pd_idx(virt),   VMM_WRITABLE | VMM_USER);
    pt[pt_idx(virt)] = (phys & ~0xFFFULL) | VMM_PRESENT | flags;
}

void vmm_unmap_page(pagemap_t *pml4_phys, uint64_t virt) {
    uint64_t *pml4 = phys_to_virt((uint64_t)pml4_phys);
    if (!(pml4[pml4_idx(virt)] & VMM_PRESENT)) return;
    uint64_t *pdpt = phys_to_virt(pml4[pml4_idx(virt)] & ~0xFFFULL);
    if (!(pdpt[pdpt_idx(virt)] & VMM_PRESENT)) return;
    uint64_t *pd   = phys_to_virt(pdpt[pdpt_idx(virt)] & ~0xFFFULL);
    if (!(pd[pd_idx(virt)] & VMM_PRESENT)) return;
    uint64_t *pt   = phys_to_virt(pd[pd_idx(virt)] & ~0xFFFULL);
    pt[pt_idx(virt)] = 0;
    // Invalidate TLB entry
    __asm__ volatile ("invlpg (%0)" :: "r"(virt) : "memory");
}

pagemap_t *vmm_new_pagemap(void) {
    uint64_t *pml4 = alloc_table();

    // Copy kernel higher-half entries from kernel pagemap
    if (kernel_pagemap) {
        uint64_t *kpml4 = phys_to_virt((uint64_t)kernel_pagemap);
        for (int i = 256; i < 512; i++) {
            pml4[i] = kpml4[i];
        }
    }
    return (pagemap_t *)virt_to_phys(pml4);
}

void vmm_switch_pagemap(pagemap_t *pml4_phys) {
    __asm__ volatile ("mov %0, %%cr3" :: "r"((uint64_t)pml4_phys) : "memory");
}

// ── Init ─────────────────────────────────────────────────────────────────────

static void serial_hex(uint64_t val) {
    char buf[17]; buf[16] = '\0';
    for (int i = 15; i >= 0; i--) {
        int n = val & 0xF;
        buf[i] = n < 10 ? '0' + n : 'a' + n - 10;
        val >>= 4;
    }
    char *p = buf;
    while (*p == '0' && *(p+1) != '\0') p++;
    serial_puts("0x"); serial_puts(p);
}

void vmm_init(uint64_t hhdm_offset) {
    hhdm_off = hhdm_offset;
    serial_puts("[VMM] HHDM offset: ");
    serial_hex(hhdm_offset);
    serial_puts("\n");

    // Read Limine's current PML4 from CR3
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    uint64_t *limine_pml4 = phys_to_virt(cr3 & ~0xFFFULL);

    // New kernel PML4: copy all entries from Limine's PML4
    uint64_t *pml4 = alloc_table();
    for (int i = 0; i < 512; i++) pml4[i] = limine_pml4[i];
    kernel_pagemap = (pagemap_t *)virt_to_phys(pml4);

    vmm_switch_pagemap(kernel_pagemap);
    serial_puts("[VMM] Paging active, kernel pagemap loaded.\n");
}
