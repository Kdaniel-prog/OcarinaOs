/* kernel/mm/physical/page_runs.h — scatter-gather page runs (like a Linux sg_table) for device buffers; see docs/kernel/memory.md. */
#pragma once
#include <stdint.h>
#include "mm/heap/memory_tag.h"

#define PAGE_RUNS_PAGE_SIZE      4096
#define PAGE_RUNS_RUN_PAGES_MAX  512    /* 2 MiB runs: few device memory entries, no large contiguous block */

/* Physically contiguous pages; first_page is the run's page index inside the buffer. */
typedef struct {
    uint64_t physical_address;
    uint64_t page_count;
    uint64_t first_page;
} page_run_t;

#define PAGE_RUNS_PER_CHUNK (PAGE_RUNS_PAGE_SIZE / sizeof(page_run_t))

/* Runs in buffer order, stored in page-sized chunks, so describing a big buffer needs no large contiguous block.
   A buffer with few runs keeps them in a small heap array (first_chunk_capacity < PAGE_RUNS_PER_CHUNK) instead of a page. */
typedef struct {
    page_run_t **chunks;
    uint32_t run_count;
    uint32_t chunk_capacity;
    uint32_t first_chunk_capacity;
} page_runs_t;

static inline page_run_t *page_runs_entry(const page_runs_t *runs, uint32_t index) {
    return &runs->chunks[index / PAGE_RUNS_PER_CHUNK][index % PAGE_RUNS_PER_CHUNK];
}

/* page_count pages (not zeroed) in runs that shrink from 2 MiB when memory is fragmented; 0 when memory runs out. */
int  page_runs_allocate(page_runs_t *runs, uint64_t page_count, memory_tag_t tag);
void page_runs_free(page_runs_t *runs);
/* Run that holds page_index, by binary search; NULL past the end. */
const page_run_t *page_runs_find(const page_runs_t *runs, uint64_t page_index);
