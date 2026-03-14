/*
 * pmm.h — OcarinaOs Physical Memory Manager
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

/*
 * Limine protocol header — provides struct limine_memmap_response
 * and struct limine_memmap_entry.
 * Path is relative to kernel/mm/ where this header lives.
 */
#include "../../hal/limine_requests.h"

/* Initialise the bitmap PMM from the Limine memory map.
 * hhdm_offset: the HHDM base virtual address (phys + hhdm_offset = virt).
 * Storing the bitmap at its HHDM address keeps it accessible from any
 * pagemap — including kernel-thread pagemaps that lack identity mapping. */
void   pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset);

/* Allocate one 4 KB physical page — returns physical address, or NULL on OOM */
void  *pmm_alloc(void);

/* Free a previously allocated page */
void   pmm_free(void *page);

/* Return the number of currently free physical pages */
size_t pmm_free_pages(void);

/*
 * pmm_alloc_contiguous — allocate n physically-contiguous 4 KB pages.
 *
 * Returns the base physical address of the first page, or NULL if no
 * contiguous run of n free pages exists.  Used by drivers that need a
 * single scatter-gather entry (e.g. VirtIO-GPU backbuffer, virtqueues).
 */
void  *pmm_alloc_contiguous(uint64_t n);

/*
 * pmm_free_contiguous — free n physically-contiguous pages previously
 * returned by pmm_alloc_contiguous().  base must be the original base
 * physical address; pages are freed one-by-one via pmm_free().
 */
void   pmm_free_contiguous(void *base, uint64_t n);