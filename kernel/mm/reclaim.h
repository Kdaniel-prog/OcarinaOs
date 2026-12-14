/* kernel/mm/reclaim.h — watermarks, the reclaim thread and direct reclaim (see docs/memory.md, "Reclaim"). */
#pragma once
#include <stdint.h>
#include "memory_tag.h"

/* One pass over user page tables: frees or unmaps up to target pages that were not used since the last pass. */
typedef struct reclaim_scan {
    uint64_t target;
    uint64_t freed;              /* pages given back to the PMM (lazily freed pages, pages written to swap) */
    uint64_t unmapped;           /* file pages unmapped, so the page cache can drop them */
    uint64_t scanned;
    uint64_t budget;             /* present PTEs to look at before giving up */
    int      swap;               /* anonymous pages may go to swap */
} reclaim_scan_t;

/* Computes the watermarks and starts the reclaim thread (after the scheduler is up). */
void     reclaim_initialize(void);
/* The Linux personality scans its address spaces (a CPU clock over the page tables, no reverse map). */
void     reclaim_set_scanner(void (*scanner)(reclaim_scan_t *scan));
/* Every user and page-cache page comes from here: wakes the reclaim thread below low, reclaims itself below min. */
void    *page_allocate_reclaiming(memory_tag_t tag);
/* Free memory is below the low watermark: optional allocations (readahead) wait. */
int      reclaim_memory_low(void);
/* Runs when an allocation still fails after direct reclaim: 1 when memory may have been freed (a process was killed). */
void     reclaim_set_out_of_memory_handler(int (*handler)(void));
/* vm.swappiness (0..200): how much anonymous memory reclaim takes compared with file pages. */
extern int64_t reclaim_swappiness;
