/* kernel/mm/physical/page_runs.c — scatter-gather page runs (like a Linux sg_table) for device buffers; see docs/kernel/memory.md. */
#include "page_runs.h"
#include "pmm.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"

#define FIRST_CHUNK_CAPACITY 4

void page_runs_free(page_runs_t *runs) {
    for (uint32_t index = 0; index < runs->run_count; index++) {
        const page_run_t *run = page_runs_entry(runs, index);
        pmm_free_contiguous((void *)run->physical_address, run->page_count);
    }
    uint32_t chunk_count = (uint32_t)((runs->run_count + PAGE_RUNS_PER_CHUNK - 1) / PAGE_RUNS_PER_CHUNK);
    for (uint32_t index = 0; index < chunk_count; index++) {
        if (index == 0 && runs->first_chunk_capacity < PAGE_RUNS_PER_CHUNK) kfree(runs->chunks[0]);
        else pmm_free((void *)virt_to_phys(runs->chunks[index]));
    }
    kfree(runs->chunks);
    *runs = (page_runs_t){ 0 };
}

/* The chunk pointer array doubles; the runs themselves never move. */
static int chunks_grow(page_runs_t *runs) {
    uint32_t capacity = runs->chunk_capacity ? runs->chunk_capacity * 2 : FIRST_CHUNK_CAPACITY;
    page_run_t **chunks = kmalloc((uint64_t)capacity * sizeof(*chunks));
    if (!chunks) return 0;
    for (uint32_t index = 0; index < runs->chunk_capacity; index++) chunks[index] = runs->chunks[index];
    kfree(runs->chunks);
    runs->chunks = chunks;
    runs->chunk_capacity = capacity;
    return 1;
}

/* The first chunk doubles on the slab heap (a 64 KiB buffer costs 24 bytes, not a page) until it would fill a page. */
static int first_chunk_grow(page_runs_t *runs, memory_tag_t tag) {
    uint32_t capacity = runs->first_chunk_capacity ? runs->first_chunk_capacity * 2 : 1;
    page_run_t *chunk;
    if (capacity * 2 > PAGE_RUNS_PER_CHUNK) {
        capacity = PAGE_RUNS_PER_CHUNK;
        void *page = pmm_allocate_page(tag);
        chunk = page ? phys_to_virt((uint64_t)page) : NULL;
    } else {
        chunk = kmalloc((uint64_t)capacity * sizeof(page_run_t));
    }
    if (!chunk) return 0;
    for (uint32_t index = 0; index < runs->run_count; index++) chunk[index] = runs->chunks[0][index];
    if (runs->first_chunk_capacity) kfree(runs->chunks[0]);
    runs->chunks[0] = chunk;
    runs->first_chunk_capacity = capacity;
    return 1;
}

static int run_append(page_runs_t *runs, const page_run_t *run, memory_tag_t tag) {
    uint32_t chunk_index = (uint32_t)(runs->run_count / PAGE_RUNS_PER_CHUNK);
    if (chunk_index == 0 && runs->run_count == runs->first_chunk_capacity) {
        if (!runs->chunk_capacity && !chunks_grow(runs)) return 0;
        if (!first_chunk_grow(runs, tag)) return 0;
    } else if (chunk_index > 0 && runs->run_count % PAGE_RUNS_PER_CHUNK == 0) {
        if (chunk_index == runs->chunk_capacity && !chunks_grow(runs)) return 0;
        void *page = pmm_allocate_page(tag);
        if (!page) return 0;
        runs->chunks[chunk_index] = phys_to_virt((uint64_t)page);
    }
    *page_runs_entry(runs, runs->run_count++) = *run;
    return 1;
}

int page_runs_allocate(page_runs_t *runs, uint64_t page_count, memory_tag_t tag) {
    uint64_t run_limit = page_count < PAGE_RUNS_RUN_PAGES_MAX ? page_count : PAGE_RUNS_RUN_PAGES_MAX;
    *runs = (page_runs_t){ 0 };
    for (uint64_t first_page = 0; first_page < page_count;) {
        page_run_t run = { 0, page_count - first_page < run_limit ? page_count - first_page : run_limit, first_page };
        void *physical = pmm_allocate_contiguous(run.page_count, tag);
        if (!physical && run_limit > 1) { run_limit /= 2; continue; }
        run.physical_address = (uint64_t)physical;
        if (!physical || !run_append(runs, &run, tag)) {
            if (physical) pmm_free_contiguous(physical, run.page_count);
            page_runs_free(runs);
            return 0;
        }
        first_page += run.page_count;
    }
    return 1;
}

const page_run_t *page_runs_find(const page_runs_t *runs, uint64_t page_index) {
    uint32_t low = 0, high = runs->run_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        const page_run_t *run = page_runs_entry(runs, middle);
        if (page_index < run->first_page) high = middle;
        else if (page_index >= run->first_page + run->page_count) low = middle + 1;
        else return run;
    }
    return NULL;
}
