/* kernel/mm/physical/dma.h — zeroed, physically contiguous memory that devices can reach by DMA (see docs/kernel/memory.md). */
#pragma once
#ifndef KERNEL_MM_DMA_H   /* also when reached through two include paths (sparse) */
#define KERNEL_MM_DMA_H
#include <stdint.h>
#include "mm/heap/memory_tag.h"

#define DMA_LIMIT_32_BIT 0xFFFFFFFFULL           /* highest bus address of a device with 32-bit DMA (Linux DMA_BIT_MASK(32)) */
#define DMA_LIMIT_64_BIT 0xFFFFFFFFFFFFFFFFULL

typedef struct {
    void    *virtual_address;
    uint64_t physical_address;
} dma_buffer_t;

/* Every byte of the buffer lies at or below address_limit. Returns 1 on success, 0 when no such run is free. */
int dma_allocate_tagged(uint64_t page_count, uint64_t address_limit, dma_buffer_t *buffer, memory_tag_t tag);
#define dma_allocate(page_count, address_limit, buffer) dma_allocate_tagged((page_count), (address_limit), (buffer), MEMORY_TAG)
void dma_free(uint64_t physical_address, uint64_t page_count);
/* Boot self-test: every buffer handed out so far fits its device's limit (some above 4 GiB when there is RAM there). */
void dma_self_test(void);

/* Orders descriptor writes in DMA memory before the MMIO doorbell write that hands them to the device. */
static inline void dma_memory_barrier(void) { __asm__ volatile("mfence" ::: "memory"); }
#endif
