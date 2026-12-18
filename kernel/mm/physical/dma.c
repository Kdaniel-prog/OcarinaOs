/* kernel/mm/physical/dma.c — DMA buffer allocation on top of the zoned contiguous PMM allocator (see docs/kernel/memory.md). */
#include "dma.h"
#include "pmm.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/serial.h"

#define DMA_PAGE_SIZE 4096

static uint64_t buffers_allocated;
static uint64_t buffers_above_4_gigabytes;
static uint64_t buffers_outside_limit;

static void buffer_account(const dma_buffer_t *buffer, uint64_t page_count, uint64_t address_limit) {
    uint64_t last_byte = buffer->physical_address + page_count * DMA_PAGE_SIZE - 1;
    __atomic_fetch_add(&buffers_allocated, 1, __ATOMIC_RELAXED);
    if (last_byte > DMA_LIMIT_32_BIT) __atomic_fetch_add(&buffers_above_4_gigabytes, 1, __ATOMIC_RELAXED);
    if (last_byte > address_limit) __atomic_fetch_add(&buffers_outside_limit, 1, __ATOMIC_RELAXED);
}

int dma_allocate_tagged(uint64_t page_count, uint64_t address_limit, dma_buffer_t *buffer, memory_tag_t tag) {
    void *physical = pmm_allocate_below(page_count, address_limit, tag);
    if (!physical) return 0;
    buffer->physical_address = (uint64_t)physical;
    buffer->virtual_address = phys_to_virt(buffer->physical_address);
    volatile uint64_t *words = (volatile uint64_t *)buffer->virtual_address;
    for (uint64_t word_index = 0; word_index < page_count * DMA_PAGE_SIZE / sizeof(uint64_t); word_index++)
        words[word_index] = 0;
    buffer_account(buffer, page_count, address_limit);
    return 1;
}

void dma_free(uint64_t physical_address, uint64_t page_count) {
    pmm_free_contiguous((void *)physical_address, page_count);
}

void dma_self_test(void) {
    serial_puts("[DMA] self-test: ");
    serial_put_decimal(buffers_allocated);
    serial_puts(" buffers, ");
    serial_put_decimal(buffers_above_4_gigabytes);
    serial_puts(" above 4 GiB, ");
    serial_puts(buffers_outside_limit ? "some outside their device's DMA limit (FAIL)\n" : "every buffer within its device's DMA limit\n");
}
