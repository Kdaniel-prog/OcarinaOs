/* kernel/mm/reclaim/reclaim.h — watermarks, the reclaim thread and direct reclaim (see docs/kernel/memory.md, "Reclaim"). */
#pragma once
#include <stdint.h>
#include "mm/heap/memory_tag.h"

/* Whose pages a reclaim pass may take: one cgroup's subtree (group) or the whole system (NULL), keeping protected cgroups' pages. */
#define RECLAIM_PROTECT_LOW 0    /* pages of a cgroup within memory.low or memory.min stay */
#define RECLAIM_PROTECT_MIN 1    /* only pages within memory.min stay */
typedef struct reclaim_scope {
    void    *group;              /* the cgroup reclaim works for, NULL = the system */
    int      protection;         /* RECLAIM_PROTECT_* */
    int      protection_skipped; /* a page was left because of memory.low or memory.min: another pass may take it */
    uint32_t cached_owner;       /* the memory cgroup hook's last answer, valid for one pass */
    int      cached_result;
} reclaim_scope_t;

/* One pass over user page tables: frees or unmaps up to target pages that were not used since the last pass. */
typedef struct reclaim_scan {
    uint64_t target;
    uint64_t freed;              /* pages given back to the PMM (lazily freed pages, pages written to swap) */
    uint64_t unmapped;           /* file pages unmapped, so the page cache can drop them */
    uint64_t scanned;
    uint64_t budget;             /* present PTEs to look at before giving up */
    int      swap;               /* anonymous pages may go to swap */
    reclaim_scope_t *scope;      /* NULL = every page */
} reclaim_scan_t;

/* Computes the watermarks and starts the reclaim thread (after the scheduler is up). */
void     reclaim_initialize(void);
/* The Linux personality scans its address spaces (a CPU clock over the page tables, no reverse map). */
void     reclaim_set_scanner(void (*scanner)(reclaim_scan_t *scan));
/* Direct reclaim for a cgroup limit: frees up to target pages charged inside group's subtree; returns the number freed. */
uint64_t reclaim_group(void *group, uint64_t target);
/* Every user and page-cache page comes from here: wakes the reclaim thread below low, reclaims itself below min. */
void    *page_allocate_reclaiming(memory_tag_t tag);
/* For page faults without the kernel lock: no reclaim and no sleep; NULL when memory is low or the cgroup is full,
   then the caller takes the kernel lock and uses page_allocate_reclaiming. */
void    *page_allocate_without_waiting(memory_tag_t tag);
/* Free memory is below the low watermark: optional allocations (readahead) wait. */
int      reclaim_memory_low(void);
/* Runs when an allocation still fails after direct reclaim: 1 when memory may have been freed (a process was killed). */
void     reclaim_set_out_of_memory_handler(int (*handler)(void));
/* Caches outside the page cache (the Linux shim's shrinkers) give back up to target pages of system-wide reclaim; returns how many. */
void     reclaim_set_cache_shrinker(uint64_t (*shrinker)(uint64_t target));
/* vm.swappiness (0..200): how much anonymous memory reclaim takes compared with file pages. */
extern int64_t reclaim_swappiness;
