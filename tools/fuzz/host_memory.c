/* tools/fuzz/host_memory.c — kernel heap and DMA memory on the host; the heap frees everything between inputs (docs/testing.md, "Fuzzing"). */
#include "host_kernel.h"
#include "mm/physical/dma.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include <stdlib.h>
#include <string.h>

typedef struct allocation {
    struct allocation *previous;
    struct allocation *next;
    max_align_t        payload[];
} allocation_t;

static allocation_t *live_allocations;

void *heap_allocate(size_t size, memory_tag_t tag) {
    (void)tag;
    allocation_t *allocation = malloc(sizeof(allocation_t) + size);
    if (!allocation) return NULL;
    allocation->previous = NULL;
    allocation->next = live_allocations;
    if (live_allocations) live_allocations->previous = allocation;
    live_allocations = allocation;
    return allocation->payload;
}

void kfree(void *pointer) {
    if (!pointer) return;
    allocation_t *allocation = (allocation_t *)((char *)pointer - offsetof(allocation_t, payload));
    if (allocation->previous) allocation->previous->next = allocation->next; else live_allocations = allocation->next;
    if (allocation->next) allocation->next->previous = allocation->previous;
    free(allocation);
}

void host_heap_release_all(void) {
    while (live_allocations) kfree(live_allocations->payload);
}

/* DMA pages come from the same list as the heap, so host_heap_release_all frees what a disk left behind. */
int dma_allocate_tagged(uint64_t page_count, uint64_t address_limit, dma_buffer_t *buffer, memory_tag_t tag) {
    (void)address_limit;
    buffer->virtual_address = heap_allocate(page_count * 4096, tag);
    if (buffer->virtual_address) memset(buffer->virtual_address, 0, page_count * 4096);
    buffer->physical_address = (uint64_t)(uintptr_t)buffer->virtual_address;   /* the memory disk reads it back as a pointer */
    return buffer->virtual_address != NULL;
}

void dma_free(uint64_t physical_address, uint64_t page_count) {
    (void)page_count;
    kfree((void *)(uintptr_t)physical_address);
}

#define HOST_RAM_PAGES (512u * 256u)   /* the 512 MiB the test boots use */

size_t pmm_total_pages(void) { return HOST_RAM_PAGES; }
