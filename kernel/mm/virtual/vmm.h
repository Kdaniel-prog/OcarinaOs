/*
 * vmm.h — OcarinaOs Virtual Memory Manager
 */
/* An include guard, not #pragma once: Sparse sees this header under several relative paths. */
#ifndef OCARINA_VMM_H
#define OCARINA_VMM_H
#include <stdint.h>
#include <stddef.h>
#include "mm/heap/memory_tag.h"

/* ── x86_64 page table entry flags ──────────────────────────────────────── */
#define VMM_PRESENT   (1ULL << 0)
#define VMM_WRITABLE  (1ULL << 1)
#define VMM_USER      (1ULL << 2)
#define VMM_ACCESSED  (1ULL << 5)    /* set by the CPU on any access through the PTE */
#define VMM_DIRTY     (1ULL << 6)    /* set by the CPU on a write through the PTE */
#define VMM_WRITE_THROUGH (1ULL << 3)
#define VMM_CACHE_DISABLE (1ULL << 4)
#define VMM_HUGE      (1ULL << 7)    /* 2 MiB (PD) or 1 GiB (PDPT) leaf */
#define VMM_PAT_SMALL (1ULL << 7)    /* PAT index bit 2 in a 4 KiB PTE */
#define VMM_PAT_LARGE (1ULL << 12)   /* PAT index bit 2 in a 2 MiB or 1 GiB leaf */
#define VMM_OWNED_PAGE (1ULL << 9)   /* available bit: the PTE holds a page reference, dropped on unmap */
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

/* Device memory window (ioremap): PML4 entry 507, 512 GiB, used by nothing else; see docs/kernel/memory.md. */
#define MMIO_WINDOW_BASE 0xFFFFFD8000000000ULL
#define MMIO_WINDOW_END  0xFFFFFE0000000000ULL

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
uint64_t  *vmm_try_create_pte(pagemap_t *pml4, uint64_t virt);   /* NULL when no page is free for a table */

/* ioremap: maps device memory uncached into the MMIO window (2 MiB pages where aligned); NULL when out of space or memory. */
void *vmm_map_mmio(uint64_t physical, uint64_t size);
/* Same with write-combining (PAT entry 5 in Limine's layout), for framebuffers and other linear device RAM. */
void *vmm_map_mmio_write_combining(uint64_t physical, uint64_t size);
/* Aliases of borrowed RAM pages with memory_type's PTE bits (PWT, PCD, PAT; 0 = write-back). Keep the pages alive until unmap returns. */
void *vmm_map_page_array(const uint64_t *physical, uint32_t count, uint64_t memory_type);
uint64_t vmm_page_array_physical(const void *address);
/* iounmap: takes any address inside a mapping; the range is reused only after every CPU has flushed it. */
void  vmm_unmap_mmio(volatile void *address);
/* Boot self-test: a 2 GiB write-combining BAR mapped and unmapped 100 times with 2 MiB pages, no table leaked. */
void  vmm_mmio_self_test(void);
/* Zeroed pages a loader maps for a new image or stack, owned by the page map and charged to tag. */
typedef struct vmm_page_range {
    uint64_t     start;        /* page aligned, inside user space (the caller checks) */
    uint64_t     page_count;
    uint64_t     flags;        /* VMM_USER, VMM_WRITABLE, VMM_NX */
    memory_tag_t tag;
} vmm_page_range_t;
/* 0, or -1 when memory runs out (pages mapped so far stay owned). Mapped pages are kept: sections may share a page. */
int        vmm_map_zeroed_pages(pagemap_t *pagemap, const vmm_page_range_t *range);
/* Copies kernel bytes into pages mapped in another page map; -1 when a page is missing. */
int        vmm_copy_to_pagemap(pagemap_t *pagemap, uint64_t address, const void *source, uint64_t length);
/* Frees the user half (owned pages and page tables) and the PML4; the page map must not be loaded on any CPU. */
void       vmm_release_user_pagemap(pagemap_t *pagemap);

/* Maps firmware tables (ACPI) that base revision 3 leaves out of the HHDM, read-only and NX; returns the HHDM address. */
void *vmm_map_firmware_memory(uint64_t phys, uint64_t size);
/* Same, writable, for AML: RAM stays cacheable, anything else (device registers) is uncached; the mapping is permanent. */
void *vmm_map_firmware_region(uint64_t phys, uint64_t size);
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
    int        stopped;       /* a visitor sets it to end the walk early */
    int        non_present;   /* also visit non-zero entries that are not present (swap entries) */
} page_table_walk_t;
/* Calls walk->visit for every present PTE in the range, skipping absent tables: O(present tables), not O(range). */
void vmm_walk_range(page_table_walk_t *walk);
#endif
