/* kernel/mm/dma.c — DMA buffer allocation on top of the contiguous PMM allocator. */
#include "dma.h"
#include "pmm.h"
#include "vmm.h"

#define DMA_PAGE_SIZE 4096

int dma_allocate_tagged(uint64_t page_count, dma_buffer_t *buffer, memory_tag_t tag) {
    void *physical = pmm_allocate_contiguous(page_count, tag);
    if (!physical) return 0;
    buffer->physical_address = (uint64_t)physical;
    buffer->virtual_address = phys_to_virt(buffer->physical_address);
    volatile uint64_t *words = (volatile uint64_t *)buffer->virtual_address;
    for (uint64_t word_index = 0; word_index < page_count * DMA_PAGE_SIZE / sizeof(uint64_t); word_index++)
        words[word_index] = 0;
    return 1;
}

void dma_free(uint64_t physical_address, uint64_t page_count) {
    pmm_free_contiguous((void *)physical_address, page_count);
}
