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
#define VMM_DIRTY     (1ULL << 6)    /* set by the CPU on a write through the PTE */
#define VMM_WRITE_THROUGH (1ULL << 3)
#define VMM_CACHE_DISABLE (1ULL << 4)
#define VMM_HUGE      (1ULL << 7)    /* 2 MiB (PD) or 1 GiB (PDPT) leaf */
#define VMM_NX        (1ULL << 63)
#define VMM_ADDRESS_MASK 0x000FFFFFFFFFF000ULL   /* physical address bits of a PTE */
#define VMM_PAGE_SIZE          0x1000ULL
#define VMM_LARGE_PAGE_SIZE    0x200000ULL
#define VMM_ENTRIES_PER_TABLE  512
#define VMM_HIGHER_HALF_FIRST_ENTRY 256
#define VMM_USER_HALF_END      0x0000800000000000ULL
#define VMM_SIGN_EXTENSION     0xFFFF000000000000ULL   /* bits 48-63 of every higher-half address */

/* ── Virtual address space layout ───────────────────────────────────────── */
#define KERNEL_BASE   0xFFFFFFFF80000000ULL   /* kernel -2 GB               */
#define HHDM_BASE     0xFFFF800000000000ULL   /* Higher Half Direct Map base */

/*
 * MMIO bump-allocator window: 1 GB just below the kernel.
 * Device MMIO BARs at high physical addresses are not covered by the HHDM,
 * so vmm_map_mmio() carves virtual addresses out of this range and maps them
 * explicitly with Present+Writable (no NX, no cache-disable flag needed —
 * the MTRRs / PAT handle cacheability on QEMU/KVM).
 */
#define MMIO_VIRT_BASE  0xFFFFFFFF40000000ULL  /* start of MMIO window      */
#define MMIO_VIRT_END   0xFFFFFFFF80000000ULL  /* == KERNEL_BASE (exclusive) */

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
/* Returns a pointer to the last-level PTE for virt, creating tables if create != 0 (NULL if absent). */
uint64_t  *vmm_get_pte(pagemap_t *pml4, uint64_t virt, int create);

/*
 * vmm_map_mmio — map a physical MMIO region into the kernel MMIO window.
 *
 * Maps `size` bytes (rounded up to 4 KB pages) starting at physical address
 * `phys` into the next free slot of the MMIO virtual window and returns the
 * corresponding kernel virtual address.  Panics if the window is exhausted.
 *
 * The mapping is installed in kernel_pagemap and therefore visible to every
 * process (higher-half entries are shared via vmm_new_pagemap).
 */
uint64_t vmm_map_mmio(uint64_t phys, uint64_t size);

/* Maps firmware tables (ACPI) that base revision 3 leaves out of the HHDM, read-only and NX; returns the HHDM address. */
void *vmm_map_firmware_memory(uint64_t phys, uint64_t size);
/* New pagemap with the kernel half plus an identity map of [0, limit) in 2 MiB pages, for UEFI runtime calls. */
pagemap_t *vmm_new_identity_pagemap(uint64_t limit);
/* Boot self-test: no lower-half entries, no user bit and no writable+executable page in the kernel half (OCARINA-WX-OK). */
void vmm_check_kernel_mappings(void);

/* ── Kernel pagemap (set during vmm_init) ────────────────────────────────── */
extern pagemap_t *kernel_pagemap;
/* Range walk over the 4 KiB PTEs of a user range (the user half has no large pages). */
typedef struct page_table_walk {
    pagemap_t *pagemap;
    uint64_t   start, end;    /* page aligned, end <= VMM_USER_HALF_END */
    void     (*visit)(struct page_table_walk *walk, uint64_t *pte, uint64_t address);
    void      *context;
} page_table_walk_t;
/* Calls walk->visit for every present PTE in the range, skipping absent tables: O(present tables), not O(range). */
void vmm_walk_range(page_table_walk_t *walk);
