/*
 * vmm.h — OcarinaOs Virtual Memory Manager
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

/* ── x86_64 page table entry flags ──────────────────────────────────────── */
#define VMM_PRESENT   (1ULL << 0)
#define VMM_WRITABLE  (1ULL << 1)
#define VMM_USER      (1ULL << 2)
#define VMM_NX        (1ULL << 63)

/* ── Virtual address space layout ───────────────────────────────────────── */
#define KERNEL_BASE   0xFFFFFFFF80000000ULL   /* kernel -2 GB               */
#define HHDM_BASE     0xFFFF800000000000ULL   /* Higher Half Direct Map base */

/* A pagemap is just the physical address of a PML4 table */
typedef uint64_t pagemap_t;

/* ── Initialisation ──────────────────────────────────────────────────────── */
void vmm_init(uint64_t hhdm_offset);

/* ── Address translation helpers (kernel internal) ──────────────────────── */
void    *phys_to_virt(uint64_t phys);
uint64_t virt_to_phys(void *virt);

/* ── Per-process pagemap management ─────────────────────────────────────── */
pagemap_t *vmm_new_pagemap(void);
void       vmm_map_page  (pagemap_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags);
void       vmm_unmap_page(pagemap_t *pml4, uint64_t virt);
void       vmm_switch_pagemap(pagemap_t *pml4);

/* ── Kernel pagemap (set during vmm_init) ────────────────────────────────── */
extern pagemap_t *kernel_pagemap;