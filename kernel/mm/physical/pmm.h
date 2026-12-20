/* kernel/mm/physical/pmm.h — physical page allocator with per-subsystem accounting (see docs/kernel/memory.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "mm/heap/memory_tag.h"
#include "hal/platform/limine/limine_requests.h"

/* Before pmm_init: one physical range the allocator must never hand out (pstore's ramoops region, docs/kernel/crash-capture.md). */
void   pmm_reserve_before_init(uint64_t base, uint64_t length);
/* Physical address of the one page below 1 MiB that pmm_init kept for the real-mode trampoline; 0 when there was none. */
uint64_t pmm_real_mode_page(void);
/* Builds the allocator from the Limine memory map; its metadata lives in the HHDM so every pagemap sees it. */
void   pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset);

/* One 4 KiB page charged to tag, with one reference: physical address, or NULL when memory is exhausted. */
void  *pmm_allocate_page(memory_tag_t tag);
#define pmm_alloc() pmm_allocate_page(MEMORY_TAG)
/* Drops one reference; the page is free again when the last one is gone. */
void   pmm_free(void *page);
/* Adds a reference to an allocated page; returns 0 (and does nothing) for free pages and memory the PMM does not manage. */
int    pmm_page_reference(uint64_t physical);
/* A long-term pin (io_uring registered buffers): a reference that keeps fork from sharing the page; 0 when the page is free or has 255 pins. */
int    pmm_page_pin(uint64_t physical);
void   pmm_page_unpin(uint64_t physical);
int    pmm_page_pinned(uint64_t physical);
/* References held on the page; 0 for free pages and memory the PMM does not manage. */
uint32_t pmm_page_references(uint64_t physical);
/* The memory cgroup an allocated page is charged to (page_owner.h): PAGE_OWNER_NONE for free pages and memory the PMM does not manage. */
uint32_t pmm_page_owner(uint64_t physical);
void     pmm_page_owner_set(uint64_t physical, uint32_t owner);
/* Tag an allocated page is charged to, or MEMORY_TAG_COUNT for free pages and memory the PMM does not manage. */
memory_tag_t pmm_page_tag(uint64_t physical);

/* page_count physically contiguous pages (DMA rings, kernel stacks): base physical address or NULL. */
void  *pmm_allocate_contiguous(uint64_t page_count, memory_tag_t tag);
#define pmm_alloc_contiguous(page_count) pmm_allocate_contiguous((page_count), MEMORY_TAG)
/* Like pmm_allocate_contiguous, but every page lies at or below highest_address (a DMA mask); masks under 32 bits get NULL. */
void  *pmm_allocate_below(uint64_t page_count, uint64_t highest_address, memory_tag_t tag);
void   pmm_free_contiguous(void *base, uint64_t page_count);
/* A contiguous run that remembers its length, so it can be freed from its base address alone (large kmalloc). */
void    *pmm_allocate_block(uint64_t page_count, memory_tag_t tag);
/* The same, with every page at or below highest_address (a DMA mask), like pmm_allocate_below. */
void    *pmm_allocate_block_below(uint64_t page_count, uint64_t highest_address, memory_tag_t tag);
/* Length of the block that starts at physical, or 0 when no live block starts there. */
uint64_t pmm_block_pages(uint64_t physical);
/* Frees the whole block that starts at physical; returns its length, or 0 (and does nothing) when there is none. */
uint64_t pmm_free_block(uint64_t physical);
/* Linux split_page: every page of the block becomes a block of its own, freed by itself. */
void     pmm_split_block(uint64_t physical);

size_t   pmm_free_pages(void);
size_t   pmm_total_pages(void);
/* Pages currently charged to tag. */
uint64_t pmm_tag_pages(memory_tag_t tag);
