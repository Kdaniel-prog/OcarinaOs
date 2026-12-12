/* kernel/mm/dma.h — zeroed, physically contiguous memory that devices can reach by DMA. */
#pragma once
#include <stdint.h>

typedef struct {
    void    *virtual_address;
    uint64_t physical_address;
} dma_buffer_t;

/* Returns 1 on success, 0 when no contiguous run of page_count pages is free. */
int dma_allocate(uint64_t page_count, dma_buffer_t *buffer);
void dma_free(uint64_t physical_address, uint64_t page_count);

/* Orders descriptor writes in DMA memory before the MMIO doorbell write that hands them to the device. */
static inline void dma_memory_barrier(void) { __asm__ volatile("mfence" ::: "memory"); }
