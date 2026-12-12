/* kernel/mm/pmm.h — physical page allocator with per-subsystem accounting (see docs/memory.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "memory_tag.h"
#include "platform/limine_requests.h"

/* Builds the allocator from the Limine memory map; its metadata lives in the HHDM so every pagemap sees it. */
void   pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset);

/* One 4 KiB page charged to tag, with one reference: physical address, or NULL when memory is exhausted. */
void  *pmm_allocate_page(memory_tag_t tag);
#define pmm_alloc() pmm_allocate_page(MEMORY_TAG)
/* Drops one reference; the page is free again when the last one is gone. */
void   pmm_free(void *page);
/* Adds a reference to an allocated page; returns 0 (and does nothing) for free pages and memory the PMM does not manage. */
int    pmm_page_reference(uint64_t physical);

/* page_count physically contiguous pages (DMA rings, kernel stacks): base physical address or NULL. */
void  *pmm_allocate_contiguous(uint64_t page_count, memory_tag_t tag);
#define pmm_alloc_contiguous(page_count) pmm_allocate_contiguous((page_count), MEMORY_TAG)
void   pmm_free_contiguous(void *base, uint64_t page_count);

size_t   pmm_free_pages(void);
size_t   pmm_total_pages(void);
/* Pages currently charged to tag. */
uint64_t pmm_tag_pages(memory_tag_t tag);
