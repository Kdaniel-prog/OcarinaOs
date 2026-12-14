/* kernel/mm/dma.h — zeroed, physically contiguous memory that devices can reach by DMA. */
#pragma once
#include <stdint.h>
#include "memory_tag.h"

typedef struct {
    void    *virtual_address;
    uint64_t physical_address;
} dma_buffer_t;

/* Returns 1 on success, 0 when no contiguous run of page_count pages is free. */
int dma_allocate_tagged(uint64_t page_count, dma_buffer_t *buffer, memory_tag_t tag);
#define dma_allocate(page_count, buffer) dma_allocate_tagged((page_count), (buffer), MEMORY_TAG)
void dma_free(uint64_t physical_address, uint64_t page_count);

/* Orders descriptor writes in DMA memory before the MMIO doorbell write that hands them to the device. */
static inline void dma_memory_barrier(void) { __asm__ volatile("mfence" ::: "memory"); }
